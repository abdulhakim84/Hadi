#include "radio_player.h"
#include "application.h"
#include "board.h"
#include "oled_display.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_mp3_dec.h>
#include <esp_audio_simple_dec.h>
#include <esp_audio_simple_dec_default.h>
#include <esp_ae_rate_cvt.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <freertos/stream_buffer.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

#define TAG "Radio"

static const char* RADIO_URL = "https://dn601703.us.archive.org/0/items/SheilaOn7FullAlbumMusimYangBaik/Selamat%20Datang.mp3";
static const int64_t RADIO_DURATION_US = 5LL * 60 * 1000000;  // 5 menit
static const int RADIO_MAX_FAILURES = 3;

// Ring buffer antara task download dan task decode/putar.
// Menyerap jitter jaringan supaya speaker tidak kehabisan data (kresek).
static const size_t RING_BYTES_PSRAM = 128 * 1024;
static const size_t PREBUFFER_BYTES_PSRAM = 32 * 1024;   // sekitar 2 detik @128kbps
static const size_t RING_BYTES_INTERNAL = 32 * 1024;
static const size_t PREBUFFER_BYTES_INTERNAL = 16 * 1024;
static const int64_t PREBUFFER_TIMEOUT_US = 15LL * 1000000;
static const int DOWNLOAD_TASK_STACK = 6144;
static const int RADIO_TASK_STACK = 16384;  // HTTP + decoder + resampler butuh stack besar
static const int MAX_CONSECUTIVE_DECODE_ERRORS = 50;

namespace {

struct DownloadCtx {
    esp_http_client_handle_t client = nullptr;
    StreamBufferHandle_t sb = nullptr;
    SemaphoreHandle_t done = nullptr;
    std::atomic<bool> stop{false};
    std::atomic<bool> eof{false};
};

void DownloadTask(void* arg) {
    auto* ctx = static_cast<DownloadCtx*>(arg);
    {
        std::vector<uint8_t> buf(2048);
        int idle_retries = 0;
        while (!ctx->stop) {
            int len = esp_http_client_read(ctx->client, (char*)buf.data(), buf.size());
            if (len == -ESP_ERR_HTTP_EAGAIN) {
                if (++idle_retries > 3) {
                    ESP_LOGW(TAG, "Stream tidak mengirim data");
                    break;
                }
                continue;
            }
            idle_retries = 0;
            if (len <= 0) {
                ESP_LOGW(TAG, "Stream terputus (read=%d)", len);
                break;
            }
            size_t sent = 0;
            while (sent < (size_t)len && !ctx->stop) {
                sent += xStreamBufferSend(ctx->sb, buf.data() + sent, len - sent,
                                          pdMS_TO_TICKS(500));
            }
        }
    }
    ctx->eof = true;
    xSemaphoreGive(ctx->done);  // terakhir kali ctx disentuh
    vTaskDelete(nullptr);
}

}  // namespace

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
    if (xTaskCreate(TaskEntry, "radio", RADIO_TASK_STACK, args, 3, nullptr) != pdPASS) {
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
    config.buffer_size = 2048;
    config.buffer_size_tx = 2048;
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

    // Pilih decoder dari Content-Type (MP3 atau AAC)
    bool is_aac = false;
    char* content_type = nullptr;
    if (esp_http_client_get_header(client, "Content-Type", &content_type) == ESP_OK &&
        content_type != nullptr) {
        std::string ct(content_type);
        std::transform(ct.begin(), ct.end(), ct.begin(), ::tolower);
        ESP_LOGI(TAG, "Content-Type: %s", ct.c_str());
        is_aac = ct.find("aac") != std::string::npos;
    } else {
        ESP_LOGW(TAG, "Content-Type tidak ada, dianggap MP3");
    }

    static bool decoders_registered = false;
    if (!decoders_registered) {
        esp_mp3_dec_register();
        esp_audio_simple_dec_register_default();
        decoders_registered = true;
    }
    esp_audio_simple_dec_cfg_t dec_cfg = {};
    dec_cfg.dec_type = is_aac ? ESP_AUDIO_SIMPLE_DEC_TYPE_AAC : ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    esp_audio_simple_dec_handle_t decoder = nullptr;
    if (esp_audio_simple_dec_open(&dec_cfg, &decoder) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Gagal membuka decoder %s", is_aac ? "AAC" : "MP3");
        esp_http_client_cleanup(client);
        return false;
    }

    // Ring buffer: utamakan PSRAM, cadangan di RAM internal
    DownloadCtx ctx;
    ctx.client = client;
    size_t prebuffer = PREBUFFER_BYTES_PSRAM;
    ctx.sb = xStreamBufferCreateWithCaps(RING_BYTES_PSRAM, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ctx.sb == nullptr) {
        prebuffer = PREBUFFER_BYTES_INTERNAL;
        ctx.sb = xStreamBufferCreateWithCaps(RING_BYTES_INTERNAL, 1,
                                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    ctx.done = xSemaphoreCreateBinary();

    bool download_started = false;
    auto cleanup = [&]() {
        if (download_started) {
            ctx.stop = true;
            xSemaphoreTake(ctx.done, portMAX_DELAY);  // read berhenti paling lama 5 detik
        }
        if (ctx.sb != nullptr) vStreamBufferDeleteWithCaps(ctx.sb);
        if (ctx.done != nullptr) vSemaphoreDelete(ctx.done);
        esp_audio_simple_dec_close(decoder);
        esp_http_client_cleanup(client);
    };

    if (ctx.sb == nullptr || ctx.done == nullptr) {
        ESP_LOGE(TAG, "Gagal membuat ring buffer");
        cleanup();
        return false;
    }
    if (xTaskCreate(DownloadTask, "radio_dl", DOWNLOAD_TASK_STACK, &ctx, 4, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Gagal membuat task download");
        cleanup();
        return false;
    }
    download_started = true;

    // Prebuffer: isi dulu beberapa detik audio sebelum mulai memutar
    int64_t wait_start = esp_timer_get_time();
    while (Active(generation) && !ctx.eof &&
           xStreamBufferBytesAvailable(ctx.sb) < prebuffer &&
           esp_timer_get_time() - wait_start < PREBUFFER_TIMEOUT_US) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGI(TAG, "Prebuffer %u byte, mulai memutar", (unsigned)xStreamBufferBytesAvailable(ctx.sb));

    auto codec = Board::GetInstance().GetAudioCodec();
    std::vector<uint8_t> in(2048);
    std::vector<uint8_t> out(8192);
    std::vector<int16_t> mono;
    std::vector<int16_t> resampled;
    esp_ae_rate_cvt_handle_t resampler = nullptr;
    int resampler_rate = 0;
    bool played = false;
    bool fatal = false;
    int decode_errors = 0;

    while (Active(generation) && !fatal) {
        if (deadline_us != 0 && esp_timer_get_time() >= deadline_us) {
            break;
        }

        size_t got = xStreamBufferReceive(ctx.sb, in.data(), in.size(), pdMS_TO_TICKS(200));
        if (got == 0) {
            if (ctx.eof && xStreamBufferIsEmpty(ctx.sb)) {
                ESP_LOGW(TAG, "Stream berakhir, menyambung ulang");
                break;
            }
            continue;  // buffer kosong sementara (underrun), tunggu data
        }

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = in.data();
        raw.len = got;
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
                if (++decode_errors > MAX_CONSECUTIVE_DECODE_ERRORS) {
                    ESP_LOGE(TAG, "Terlalu banyak error decode, format kemungkinan salah");
                    fatal = true;
                }
                break;
            }
            decode_errors = 0;
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            if (frame.decoded_size == 0) {
                if (raw.consumed == 0) break;  // tidak ada kemajuan, hindari loop tanpa akhir
                continue;
            }

            esp_audio_simple_dec_info_t info = {};
            esp_audio_simple_dec_get_info(decoder, &info);
            if (info.sample_rate == 0 || info.channel == 0 || info.bits_per_sample != 16) {
                continue;
            }

            // Jadikan mono (buffer dipakai ulang, tanpa alokasi per frame)
            auto* samples = reinterpret_cast<int16_t*>(out.data());
            size_t count = frame.decoded_size / sizeof(int16_t) / info.channel;
            mono.resize(count);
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
                resampled.resize(max_out);
                uint32_t actual = max_out;
                esp_ae_rate_cvt_process(resampler, (esp_ae_sample_t)mono.data(), mono.size(),
                                        (esp_ae_sample_t)resampled.data(), &actual);
                resampled.resize(actual);
                mono.swap(resampled);
            }

            if (!Active(generation)) break;
            if (deadline_us == 0) {
                deadline_us = esp_timer_get_time() + RADIO_DURATION_US;
            }
            // Tulis langsung ke codec (AudioService tidak punya WritePcm).
            // OutputData memblokir sampai DMA I2S punya ruang, jadi sekaligus mengatur laju putar.
            codec->EnableOutput(true);
            codec->OutputData(mono);
            played = true;
        }
    }

    if (resampler != nullptr) esp_ae_rate_cvt_close(resampler);
    cleanup();
    return played && !fatal;
}
