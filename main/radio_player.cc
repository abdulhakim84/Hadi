#include "radio_player.h"
#include "application.h"
#include "board.h"
#include "oled_display.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_mp3_dec.h>
#include <esp_audio_simple_dec.h>
#include <esp_audio_simple_dec_default.h>
#include <esp_ae_rate_cvt.h>

#include <vector>

#define TAG "Radio"

static const char* RADIO_URL = "https://dn601703.us.archive.org/0/items/SheilaOn7FullAlbumMusimYangBaik/Selamat%20Datang.mp3";
static const int64_t RADIO_DURATION_US = 5LL * 60 * 1000000;  // 5 menit
static const int RADIO_MAX_FAILURES = 3;

void RadioPlayer::StartIfPending() {
    if (!pending_.exchange(false)) {
        return;
    }
    uint32_t generation = ++generation_;
    playing_ = true;

    auto& board = Board::GetInstance();
    // Matikan mode hemat daya WiFi supaya streaming tidak putus-putus
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    auto* oled = dynamic_cast<OledDisplay*>(board.GetDisplay());
    if (oled) oled->ShowText("Radio");

    struct Args { RadioPlayer* self; uint32_t generation; };
    auto* args = new Args{this, generation};
    if (xTaskCreate(TaskEntry, "radio", 8192, args, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Gagal membuat task radio");
        delete args;
        Stop();
    }
}

void RadioPlayer::Stop() {
    if (!playing_.exchange(false)) {
        return;
    }
    ++generation_;  // task lama akan keluar sendiri
    auto* oled = dynamic_cast<OledDisplay*>(Board::GetInstance().GetDisplay());
    if (oled) oled->HideText();
}

void RadioPlayer::TaskEntry(void* arg) {
    struct Args { RadioPlayer* self; uint32_t generation; };
    auto* args = static_cast<Args*>(arg);
    args->self->Run(args->generation);
    delete args;
    vTaskDelete(nullptr);
}

void RadioPlayer::Run(uint32_t generation) {
    auto& app = Application::GetInstance();

    // Tunggu suara AI benar-benar habis
    while (Active(generation) && !app.GetAudioService().IsPlaybackIdle()) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    int64_t deadline_us = 0;  // dihitung sejak audio pertama keluar
    int failures = 0;
    while (Active(generation) && failures < RADIO_MAX_FAILURES) {
        if (deadline_us != 0 && esp_timer_get_time() >= deadline_us) {
            break;
        }
        if (PlayOnce(generation, deadline_us)) {
            failures = 0;
        } else {
            failures++;
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    bool failed = failures >= RADIO_MAX_FAILURES;
    app.Schedule([this, generation, failed]() {
        if (!Active(generation)) {
            return;  // sudah dihentikan pengguna
        }
        Stop();
        auto& app = Application::GetInstance();
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        if (failed) {
            app.Alert(Lang::Strings::ERROR, "Radio gagal diputar", "cancel",
                      Lang::Sounds::OGG_EXCLAMATION);
        } else {
            app.AskRadioContinue();
        }
    });
}

bool RadioPlayer::PlayOnce(uint32_t generation, int64_t& deadline_us) {
    esp_http_client_config_t config = {};
    config.url = RADIO_URL;
    config.timeout_ms = 5000;
    config.buffer_size = 16384;
    config.buffer_size_tx = 16384;
    config.crt_bundle_attach = esp_crt_bundle_attach;  // jika dialihkan ke https
    config.user_agent = "ESP32-Radio";

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        return false;
    }

    // radiojar mengalihkan (302) ke server stream, jadi ikuti manual
    int status = 0;
    for (int i = 0; i < 5 && Active(generation); i++) {
        if (esp_http_client_open(client, 0) != ESP_OK) {
            break;
        }
        esp_http_client_fetch_headers(client);
        status = esp_http_client_get_status_code(client);
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
            break;
        }
        esp_http_client_set_redirection(client);
        esp_http_client_close(client);
    }
    if (status != 200) {
        ESP_LOGE(TAG, "HTTP status %d", status);
        esp_http_client_cleanup(client);
        return false;
    }

    esp_mp3_dec_register();
    esp_audio_simple_dec_register_default();
    esp_audio_simple_dec_cfg_t dec_cfg = {};
    dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    esp_audio_simple_dec_handle_t decoder = nullptr;
    if (esp_audio_simple_dec_open(&dec_cfg, &decoder) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Gagal membuka decoder MP3");
        esp_http_client_cleanup(client);
        return false;
    }

    auto& app = Application::GetInstance();
    auto codec = Board::GetInstance().GetAudioCodec();
    std::vector<uint8_t> in(2048);
    std::vector<uint8_t> out(8192);
    esp_ae_rate_cvt_handle_t resampler = nullptr;
    int resampler_rate = 0;
    bool played = false;

    while (Active(generation)) {
        if (deadline_us != 0 && esp_timer_get_time() >= deadline_us) {
            break;
        }
        int len = esp_http_client_read(client, (char*)in.data(), in.size());
        if (len <= 0) {
            ESP_LOGW(TAG, "Stream terputus, menyambung ulang");
            break;
        }

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = in.data();
        raw.len = len;
        while (raw.len > 0 && Active(generation)) {
            esp_audio_simple_dec_out_t frame = {};
            frame.buffer = out.data();
            frame.len = out.size();
            auto ret = esp_audio_simple_dec_process(decoder, &raw, &frame);
            if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                out.resize(frame.needed_size);
                continue;
            }
            if (ret != ESP_AUDIO_ERR_OK) {
                ESP_LOGW(TAG, "Decode error %d", ret);
                break;
            }
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            if (frame.decoded_size == 0) {
                continue;
            }

            esp_audio_simple_dec_info_t info = {};
            esp_audio_simple_dec_get_info(decoder, &info);
            if (info.sample_rate == 0 || info.channel == 0 || info.bits_per_sample != 16) {
                continue;
            }

            // Jadikan mono
            auto* samples = reinterpret_cast<int16_t*>(out.data());
            size_t count = frame.decoded_size / sizeof(int16_t) / info.channel;
            std::vector<int16_t> mono(count);
            for (size_t i = 0; i < count; i++) {
                int32_t sum = 0;
                for (int ch = 0; ch < info.channel; ch++) {
                    sum += samples[i * info.channel + ch];
                }
                mono[i] = sum / info.channel;
            }

            // Samakan sample rate dengan speaker (mis. 44100 -> 24000)
            if ((int)info.sample_rate != codec->output_sample_rate()) {
                if (resampler == nullptr || resampler_rate != (int)info.sample_rate) {
                    if (resampler != nullptr) esp_ae_rate_cvt_close(resampler);
                    resampler = nullptr;
                    esp_ae_rate_cvt_cfg_t cfg = {};
                    cfg.src_rate = info.sample_rate;
                    cfg.dest_rate = (uint32_t)codec->output_sample_rate();
                    cfg.channel = 1;
                    cfg.bits_per_sample = ESP_AUDIO_BIT16;
                    cfg.complexity = 2;
                    cfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                    esp_ae_rate_cvt_open(&cfg, &resampler);
                    resampler_rate = info.sample_rate;
                }
                if (resampler == nullptr) continue;
                uint32_t max_out = 0;
                esp_ae_rate_cvt_get_max_out_sample_num(resampler, mono.size(), &max_out);
                std::vector<int16_t> resampled(max_out);
                uint32_t actual = max_out;
                esp_ae_rate_cvt_process(resampler, (esp_ae_sample_t)mono.data(), mono.size(),
                                        (esp_ae_sample_t)resampled.data(), &actual);
                resampled.resize(actual);
                mono = std::move(resampled);
            }

            if (!Active(generation)) break;
            if (deadline_us == 0) {
                deadline_us = esp_timer_get_time() + RADIO_DURATION_US;
            }
            app.GetAudioService().WritePcm(mono);
            played = true;
        }
    }

    if (resampler != nullptr) esp_ae_rate_cvt_close(resampler);
    esp_audio_simple_dec_close(decoder);
    esp_http_client_cleanup(client);
    return played;
}
