#include "radio_player.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_mp3_dec.h>
#if __has_include(<esp_aac_dec.h>)
#include <esp_aac_dec.h>
#define RADIO_HAS_AAC 1
#endif
#include <esp_audio_simple_dec.h>
#include <esp_audio_simple_dec_default.h>
#include <esp_ae_rate_cvt.h>
#include <freertos/idf_additions.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <vector>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "oled_display.h"

#define TAG "Radio"

// Radio bawaan. Ganti URL ini untuk stasiun lain (HTTP atau HTTPS, MP3 atau AAC).
#define RADIO_DEFAULT_URL "http://stream.radiojar.com/4ywdgup3bnzuv"

#define RADIO_WAIT_IDLE_MS    90000      // tunggu percakapan selesai maksimal 90 detik
#define RADIO_BUF_PSRAM       (96 * 1024) // buffer data stream (PSRAM): sekitar 6 detik @128 kbps
#define RADIO_BUF_INTERNAL    (24 * 1024) // cadangan bila PSRAM tidak tersedia
#define RADIO_PREBUFFER_BYTES (32 * 1024) // isi buffer sebelum mulai bunyi
#define RADIO_PREBUFFER_MS    15000       // batas waktu menunggu pre-buffer
#define RADIO_DEC_BUF_SIZE    8192        // buffer data masuk ke dekoder
#define RADIO_CHUNK_MS        100         // gabungkan suara ~100 ms per kiriman ke speaker
#define RADIO_MAX_RECONNECT   4
#define RADIO_STALL_MS        10000       // tidak ada data selama ini: berhenti

RadioPlayer& RadioPlayer::GetInstance() {
    static RadioPlayer instance;
    return instance;
}

const char* RadioPlayer::DefaultUrl() { return RADIO_DEFAULT_URL; }

// Buat task dengan stack di PSRAM (pola yang sama dengan task wake word di proyek ini).
// TCB tetap di RAM internal. Stack dan TCB dipakai ulang di pemutaran berikutnya.
bool RadioPlayer::CreateTaskPsram(TaskSlot& slot, TaskFunction_t fn, const char* name,
                                  uint32_t stack_bytes, void* arg, UBaseType_t prio) {
    if (slot.stack == nullptr) {
        slot.stack = static_cast<StackType_t*>(heap_caps_malloc(stack_bytes, MALLOC_CAP_SPIRAM));
    }
    if (slot.tcb == nullptr) {
        slot.tcb = static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    }
    if (slot.stack == nullptr || slot.tcb == nullptr) return false;
    return xTaskCreateStatic(fn, name, stack_bytes, arg, prio, slot.stack, slot.tcb) != nullptr;
}

// Beri waktu idle task membersihkan task lama sebelum stack/TCB statisnya dipakai lagi
static void WaitSinceEnd(const std::atomic<int64_t>& end_us) {
    int64_t last = end_us.load();
    if (last == 0) return;
    int64_t elapsed_ms = (esp_timer_get_time() - last) / 1000;
    if (elapsed_ms < 300) vTaskDelay(pdMS_TO_TICKS(300 - elapsed_ms));
}

bool RadioPlayer::Start(const std::string& url, int minutes) {
    if (minutes < 1) minutes = 1;
    if (minutes > 60) minutes = 60;

    if (active_) {
        // Hentikan radio yang sedang jalan, lalu mulai ulang
        stop_ = true;
        for (int i = 0; i < 100 && active_; i++) vTaskDelay(pdMS_TO_TICKS(50));
        if (active_) {
            last_error_ = "radio sebelumnya belum berhenti";
            return false;
        }
    }
    url_ = url.empty() ? RADIO_DEFAULT_URL : url;
    minutes_ = minutes;
    stop_ = false;
    active_ = true;

    WaitSinceEnd(player_end_us_);
    // Stack di PSRAM dulu; jika gagal, coba RAM internal dengan stack lebih kecil
    bool ok = CreateTaskPsram(player_slot_, PlayerTask, "radio", 16384, this, 3);
    if (!ok) {
        ok = xTaskCreate(PlayerTask, "radio", 8192, this, 3, nullptr) == pdPASS;
    }
    if (!ok) {
        active_ = false;
        last_error_ = "memori tidak cukup untuk membuat task";
        ESP_LOGE(TAG, "Task pemutar gagal dibuat. RAM internal bebas %u, blok terbesar %u, PSRAM bebas %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return false;
    }
    return true;
}

void RadioPlayer::Stop() {
    stop_ = true;
}

void RadioPlayer::PlayerTask(void* arg) {
    auto* self = static_cast<RadioPlayer*>(arg);
    self->RunPlayer();
    self->player_end_us_ = esp_timer_get_time();
    self->active_ = false;
    vTaskDelete(nullptr);
}

void RadioPlayer::ReaderTask(void* arg) {
    auto* self = static_cast<RadioPlayer*>(arg);
    self->RunReader();
    self->reader_end_us_ = esp_timer_get_time();
    self->reader_done_ = true;
    vTaskDelete(nullptr);
}

// ---------------------------------------------------------------------------
// Task jaringan: ambil data stream (ikuti redirect, mendukung HTTPS) -> buffer
// ---------------------------------------------------------------------------
void RadioPlayer::RunReader() {
    constexpr size_t kReadSize = 4096;
    uint8_t* tmp = (uint8_t*)malloc(kReadSize);
    if (tmp == nullptr) return;

    int failures = 0;
    while (!stop_ && failures <= RADIO_MAX_RECONNECT) {
        esp_http_client_config_t config = {};
        config.url = url_.c_str();
        config.timeout_ms = 8000;
        config.buffer_size = 2048;
        config.buffer_size_tx = 1024;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.user_agent = "Xiaozhi-Radio/1.0";

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (client == nullptr) {
            failures++;
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        esp_http_client_set_header(client, "Icy-MetaData", "0");

        // Banyak stasiun mengalihkan (301/302) ke server stream, jadi ikuti manual
        int status = 0;
        for (int i = 0; i < 6 && !stop_; i++) {
            if (esp_http_client_open(client, 0) != ESP_OK) break;
            esp_http_client_fetch_headers(client);
            status = esp_http_client_get_status_code(client);
            if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
                break;
            }
            esp_http_client_set_redirection(client);
            esp_http_client_close(client);
        }
        if (status != 200) {
            ESP_LOGW(TAG, "HTTP status %d", status);
            esp_http_client_cleanup(client);
            failures++;
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }

        char* ct = nullptr;
        if (esp_http_client_get_header(client, "Content-Type", &ct) == ESP_OK && ct != nullptr) {
            strlcpy(content_type_, ct, sizeof(content_type_));
        }
        ESP_LOGI(TAG, "Stream tersambung, Content-Type: %s", content_type_);
        headers_ready_ = true;

        while (!stop_) {
            int n = esp_http_client_read(client, (char*)tmp, kReadSize);
            if (n <= 0) {
                ESP_LOGW(TAG, "Stream terputus (%d)", n);
                break;
            }
            failures = 0;
            size_t sent = 0;
            while (sent < (size_t)n && !stop_) {
                sent += xStreamBufferSend(stream_buf_, tmp + sent, n - sent, pdMS_TO_TICKS(500));
            }
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if (!stop_) {
            failures++;
            vTaskDelay(pdMS_TO_TICKS(1000));   // sambung ulang
        }
    }
    free(tmp);
}

// ---------------------------------------------------------------------------
// Deteksi format: ADTS (AAC) atau MP3
// ---------------------------------------------------------------------------
static esp_audio_simple_dec_type_t DetectFormat(const char* content_type, const uint8_t* d, size_t n) {
    std::string ct = content_type;
    std::transform(ct.begin(), ct.end(), ct.begin(), ::tolower);
    if (ct.find("aac") != std::string::npos || ct.find("mp4a") != std::string::npos) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    }
    if (n >= 3 && memcmp(d, "ID3", 3) == 0) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    }
    // Cari dua header ADTS berurutan (sebagian server memberi label "audio/mpeg" untuk AAC)
    for (size_t i = 0; i + 8 < n; i++) {
        if (d[i] == 0xFF && (d[i + 1] & 0xF6) == 0xF0) {
            size_t len = ((d[i + 3] & 0x03) << 11) | (d[i + 4] << 3) | (d[i + 5] >> 5);
            if (len >= 7 && i + len + 1 < n && d[i + len] == 0xFF && (d[i + len + 1] & 0xF6) == 0xF0) {
                return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
            }
        }
    }
    return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
}

// ---------------------------------------------------------------------------
// Task pemutar: buffer -> dekode -> resample -> speaker
// ---------------------------------------------------------------------------
void RadioPlayer::RunPlayer() {
    auto& app = Application::GetInstance();
    auto& audio = app.GetAudioService();
    auto& board = Board::GetInstance();
    auto* codec = board.GetAudioCodec();
    const int out_rate = codec->output_sample_rate();

    bool timed_out = false;   // waktu putar habis (normal): tanyakan lanjut atau selesai
    bool failed = false;      // gagal memutar: beri tahu pengguna

    // 1) Tunggu percakapan selesai dan suara AI habis (agar tidak bercampur)
    int waited = 0;
    while (!stop_ && (app.GetDeviceState() != kDeviceStateIdle || !audio.IsPlaybackIdle())) {
        vTaskDelay(pdMS_TO_TICKS(200));
        waited += 200;
        if (waited >= RADIO_WAIT_IDLE_MS) {
            ESP_LOGW(TAG, "Perangkat tidak standby, radio dibatalkan");
            return;
        }
    }
    if (stop_) return;

    // 2) Buffer data stream (PSRAM bila ada)
    stream_buf_ = xStreamBufferCreateWithCaps(RADIO_BUF_PSRAM, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t buf_size = RADIO_BUF_PSRAM;
    if (stream_buf_ == nullptr) {
        stream_buf_ = xStreamBufferCreateWithCaps(RADIO_BUF_INTERNAL, 1, MALLOC_CAP_8BIT);
        buf_size = RADIO_BUF_INTERNAL;
    }
    if (stream_buf_ == nullptr) {
        ESP_LOGE(TAG, "Memori buffer tidak cukup");
        app.Schedule([]() {
            Application::GetInstance().Alert(Lang::Strings::ERROR, "Radio gagal diputar", "cancel",
                                             Lang::Sounds::OGG_EXCLAMATION);
        });
        return;
    }
    ESP_LOGI(TAG, "Buffer stream %u KB", (unsigned)(buf_size / 1024));

    // Mode WiFi performa penuh supaya streaming tidak tersendat oleh penghemat daya
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    auto* oled = dynamic_cast<OledDisplay*>(board.GetDisplay());
    if (oled) oled->ShowText("Radio");   // satu argumen: cocok dengan oled_display.h versi mana pun

    static bool registered = false;
    if (!registered) {
        esp_mp3_dec_register();
#ifdef RADIO_HAS_AAC
        esp_aac_dec_register();
#endif
        esp_audio_simple_dec_register_default();
        registered = true;
    }

    uint8_t* dec_in = (uint8_t*)malloc(RADIO_DEC_BUF_SIZE);
    uint32_t pcm_cap = 8192;
    uint8_t* pcm_buf = (uint8_t*)malloc(pcm_cap);
    esp_audio_simple_dec_handle_t decoder = nullptr;
    esp_ae_rate_cvt_handle_t resampler = nullptr;
    int resampler_src_rate = 0;

    // 3) Mulai membaca stream
    reader_done_ = false;
    headers_ready_ = false;
    content_type_[0] = '\0';
    bool reader_ok = dec_in != nullptr && pcm_buf != nullptr;
    if (reader_ok) {
        WaitSinceEnd(reader_end_us_);
        // Task jaringan (TLS) cukup 8 KB di RAM internal; jika gagal, pakai stack PSRAM
        reader_ok = xTaskCreate(ReaderTask, "radio_net", 8192, this, 4, nullptr) == pdPASS;
        if (!reader_ok) {
            reader_ok = CreateTaskPsram(reader_slot_, ReaderTask, "radio_net", 12288, this, 4);
        }
    }
    if (!reader_ok) {
        ESP_LOGE(TAG, "Gagal memulai task jaringan. RAM internal bebas %u, blok terbesar %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        reader_done_ = true;
        failed = true;
        stop_ = true;
    }

    // 4) Pre-buffer: tunggu buffer terisi sebelum mulai bunyi
    int64_t prebuf_start = esp_timer_get_time();
    while (!stop_) {
        size_t avail = xStreamBufferBytesAvailable(stream_buf_);
        if (avail >= std::min<size_t>(RADIO_PREBUFFER_BYTES, buf_size / 2)) break;
        if (reader_done_) break;
        if ((esp_timer_get_time() - prebuf_start) / 1000 > RADIO_PREBUFFER_MS) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    size_t have = 0;
    if (!stop_) {
        have = xStreamBufferReceive(stream_buf_, dec_in, 2048, 0);
        if (have == 0) {
            ESP_LOGW(TAG, "Tidak ada data dari stream");
            failed = true;
            stop_ = true;
        }
    }

    // 5) Pilih dekoder (MP3 / AAC) dari Content-Type dan isi data
    if (!stop_) {
        auto type = DetectFormat(content_type_, dec_in, have);
        ESP_LOGI(TAG, "Format: %s", type == ESP_AUDIO_SIMPLE_DEC_TYPE_AAC ? "AAC" : "MP3");
        esp_audio_simple_dec_cfg_t cfg = {};
        cfg.dec_type = type;
        if (esp_audio_simple_dec_open(&cfg, &decoder) != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "Gagal membuka dekoder");
            failed = true;
            stop_ = true;
        }
    }

    std::vector<int16_t> mono, rs;           // dipakai ulang tiap frame (tanpa alokasi baru)
    mono.reserve(4096);
    rs.reserve(4096);
    std::vector<int16_t> chunk;
    const size_t chunk_target = (size_t)out_rate * RADIO_CHUNK_MS / 1000;
    chunk.reserve(chunk_target + 2048);
    int64_t deadline_us = 0;
    int64_t last_data_us = esp_timer_get_time();
    int push_failures = 0;
    bool playing = false;

    // 6) Loop utama: baca dari buffer, dekode, putar
    while (!stop_) {
        if (app.GetDeviceState() != kDeviceStateIdle) {
            break;   // wake word / percakapan dimulai: hentikan radio
        }
        if (playing && esp_timer_get_time() >= deadline_us) {
            ESP_LOGI(TAG, "Waktu habis, radio berhenti");
            timed_out = true;
            break;
        }

        // Isi ulang data masuk (sisa dari putaran sebelumnya tetap dipertahankan)
        if (have >= RADIO_DEC_BUF_SIZE) {
            // Buffer penuh tapi tidak ada hasil dekode: buang sebagian untuk mencari sinkronisasi baru
            size_t drop = 256;
            memmove(dec_in, dec_in + drop, have - drop);
            have -= drop;
        }
        size_t got = xStreamBufferReceive(stream_buf_, dec_in + have, RADIO_DEC_BUF_SIZE - have,
                                          pdMS_TO_TICKS(200));
        have += got;
        if (got > 0) {
            last_data_us = esp_timer_get_time();
        } else if (have == 0) {
            if (reader_done_ && xStreamBufferBytesAvailable(stream_buf_) == 0) {
                failed = true;   // stream berakhir sebelum waktunya
                break;
            }
            if ((esp_timer_get_time() - last_data_us) / 1000 > RADIO_STALL_MS) {
                ESP_LOGW(TAG, "Stream macet, radio berhenti");
                failed = true;
                break;
            }
            continue;
        }

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer = dec_in;
        raw.len = (uint32_t)have;
        raw.eos = false;

        while (raw.len > 0 && !stop_) {
            esp_audio_simple_dec_out_t out = {};
            out.buffer = pcm_buf;
            out.len = pcm_cap;
            auto ret = esp_audio_simple_dec_process(decoder, &raw, &out);
            if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                uint32_t need = out.needed_size > pcm_cap ? out.needed_size : pcm_cap * 2;
                uint8_t* bigger = (uint8_t*)realloc(pcm_buf, need);
                if (bigger == nullptr) { failed = true; stop_ = true; break; }
                pcm_buf = bigger;
                pcm_cap = need;
                continue;
            }
            if (ret != ESP_AUDIO_ERR_OK && raw.consumed == 0) {
                break;   // data belum lengkap satu frame: tambah data dari buffer
            }
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            raw.consumed = 0;
            if (ret != ESP_AUDIO_ERR_OK || out.decoded_size == 0) continue;

            esp_audio_simple_dec_info_t info = {};
            esp_audio_simple_dec_get_info(decoder, &info);
            if (info.sample_rate == 0 || info.channel == 0 || info.bits_per_sample != 16) continue;

            // Jadikan mono
            const int ch = info.channel;
            const int16_t* src = (const int16_t*)pcm_buf;
            size_t frames = out.decoded_size / sizeof(int16_t) / ch;
            mono.resize(frames);
            for (size_t i = 0; i < frames; i++) {
                int32_t sum = 0;
                for (int c = 0; c < ch; c++) sum += src[i * ch + c];
                mono[i] = (int16_t)(sum / ch);
            }

            // Samakan sample rate dengan speaker (pengaturan ringan agar CPU tidak terbebani)
            if ((int)info.sample_rate != out_rate) {
                if (resampler == nullptr || resampler_src_rate != (int)info.sample_rate) {
                    if (resampler) esp_ae_rate_cvt_close(resampler);
                    resampler = nullptr;
                    esp_ae_rate_cvt_cfg_t rcfg = {};
                    rcfg.src_rate = info.sample_rate;
                    rcfg.dest_rate = (uint32_t)out_rate;
                    rcfg.channel = 1;
                    rcfg.bits_per_sample = ESP_AUDIO_BIT16;
                    rcfg.complexity = 2;
                    rcfg.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                    esp_ae_rate_cvt_open(&rcfg, &resampler);
                    resampler_src_rate = info.sample_rate;
                    ESP_LOGI(TAG, "Sample rate stream %d Hz, ch %d -> speaker %d Hz",
                             (int)info.sample_rate, ch, out_rate);
                }
                if (resampler == nullptr) continue;
                uint32_t max_out = 0;
                esp_ae_rate_cvt_get_max_out_sample_num(resampler, mono.size(), &max_out);
                rs.resize(max_out);
                uint32_t actual = max_out;
                esp_ae_rate_cvt_process(resampler, (esp_ae_sample_t)mono.data(), mono.size(),
                                        (esp_ae_sample_t)rs.data(), &actual);
                rs.resize(actual);
                mono.swap(rs);
            }

            chunk.insert(chunk.end(), mono.begin(), mono.end());
            if (chunk.size() >= chunk_target) {
                if (!playing) {
                    playing = true;
                    deadline_us = esp_timer_get_time() + (int64_t)minutes_ * 60 * 1000000;
                    ESP_LOGI(TAG, "Radio mulai diputar selama %d menit", minutes_);
                }
                std::vector<int16_t> to_play = std::move(chunk);
                chunk = std::vector<int16_t>();
                chunk.reserve(chunk_target + 2048);
                if (!audio.PushPcmToPlayback(std::move(to_play))) {
                    if (++push_failures >= 5) {
                        ESP_LOGW(TAG, "Antrean suara macet, radio berhenti");
                        failed = true;
                        stop_ = true;
                    }
                } else {
                    push_failures = 0;
                }
            }
        }

        // Sisa data yang belum terpakai (frame terpotong) dipindah ke awal buffer
        if (raw.len > 0 && raw.buffer != dec_in) {
            memmove(dec_in, raw.buffer, raw.len);
        }
        have = raw.len;
    }

    // 7) Bersih-bersih
    stop_ = true;
    ESP_LOGI(TAG, "Menghentikan radio. RAM internal bebas %u (terendah %u), PSRAM bebas %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (decoder) esp_audio_simple_dec_close(decoder);
    if (resampler) esp_ae_rate_cvt_close(resampler);
    decoder = nullptr;
    resampler = nullptr;
    free(dec_in);
    free(pcm_buf);
    dec_in = nullptr;
    pcm_buf = nullptr;
    mono = std::vector<int16_t>();
    rs = std::vector<int16_t>();
    chunk = std::vector<int16_t>();

    // Tunggu task jaringan benar-benar selesai (maks 10 detik) sebelum buffer dibuang.
    // Jika belum selesai, buffer dibiarkan (bocor) daripada dibuang saat masih dipakai.
    for (int i = 0; i < 200 && !reader_done_; i++) vTaskDelay(pdMS_TO_TICKS(50));
    if (reader_done_ && stream_buf_) {
        vStreamBufferDeleteWithCaps(stream_buf_);
        stream_buf_ = nullptr;
    } else if (!reader_done_) {
        ESP_LOGW(TAG, "Task jaringan belum selesai; buffer tidak dibuang");
    }
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (oled) oled->HideText();
    ESP_LOGI(TAG, "Radio selesai");

    // Dijalankan terakhir, setelah semua memori radio dilepas
    if (timed_out) {
        // Radio selesai karena waktunya habis: AI menanyakan lanjut atau selesai
        app.Schedule([]() { Application::GetInstance().AskRadioContinue(); });
    } else if (failed) {
        app.Schedule([]() {
            Application::GetInstance().Alert(Lang::Strings::ERROR, "Radio gagal diputar", "cancel",
                                             Lang::Sounds::OGG_EXCLAMATION);
        });
    }
}
