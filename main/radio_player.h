#pragma once
#include <atomic>
#include <string>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/stream_buffer.h>

// Pemutar radio streaming (HTTP/HTTPS, MP3 atau AAC) lewat speaker perangkat.
//
// Alur: [task jaringan] -> buffer data (PSRAM) -> [task pemutar: dekode + resample] -> speaker
// Buffer di tengah menyerap jaringan yang tersendat, dan suara baru diputar setelah
// buffer terisi (pre-buffer), supaya tidak putus-putus.
class RadioPlayer {
public:
    static RadioPlayer& GetInstance();

    // Putar stream selama `minutes` menit (dihitung sejak suara mulai keluar).
    // Jika percakapan masih berlangsung, radio menunggu sampai perangkat standby.
    bool Start(const std::string& url, int minutes);
    void Stop();
    bool IsActive() const { return active_; }

    // URL radio bawaan (ubah di radio_player.cc)
    static const char* DefaultUrl();

    // --- Kompatibilitas dengan integrasi lama di application.cc / mcp_server.cc ---
    void Request() { pending_ = true; }
    void CancelRequest() { pending_ = false; }
    bool IsPending() const { return pending_; }
    bool IsPlaying() const { return active_; }
    void StartIfPending() {
        if (pending_.exchange(false)) Start(DefaultUrl(), 5);
    }

private:
    RadioPlayer() = default;
    static void PlayerTask(void* arg);
    static void ReaderTask(void* arg);
    void RunPlayer();
    void RunReader();

    std::atomic<bool> active_{false};
    std::atomic<bool> pending_{false};
    std::atomic<bool> stop_{false};
    std::atomic<bool> reader_done_{true};
    std::atomic<bool> headers_ready_{false};
    StreamBufferHandle_t stream_buf_ = nullptr;
    char content_type_[80] = {0};
    std::string url_;
    int minutes_ = 5;
};
