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
    // Alasan kegagalan terakhir dari Start() (untuk pesan ke pengguna / log)
    const char* LastError() const { return last_error_; }

    // URL radio bawaan (ubah di radio_player.cc)
    static const char* DefaultUrl();

    // --- Kompatibilitas dengan integrasi lama di application.cc / mcp_server.cc ---
    // Minta radio diputar setelah percakapan selesai (dimulai oleh StartIfPending saat standby)
    void Request(int minutes = 5) { pending_minutes_ = minutes; pending_ = true; }
    void CancelRequest() { pending_ = false; }
    bool IsPending() const { return pending_; }
    bool IsPlaying() const { return active_; }
    void StartIfPending() {
        if (pending_.exchange(false)) Start(DefaultUrl(), pending_minutes_);
    }

private:
    RadioPlayer() = default;
    static void PlayerTask(void* arg);
    static void ReaderTask(void* arg);
    void RunPlayer();
    void RunReader();

    // Slot task: stack di PSRAM (RAM internal sempit), dipakai ulang tiap kali radio diputar
    struct TaskSlot {
        StackType_t* stack = nullptr;
        StaticTask_t* tcb = nullptr;
    };
    static bool CreateTaskPsram(TaskSlot& slot, TaskFunction_t fn, const char* name,
                                uint32_t stack_bytes, void* arg, UBaseType_t prio);
    TaskSlot player_slot_;
    TaskSlot reader_slot_;
    std::atomic<int64_t> player_end_us_{0};
    std::atomic<int64_t> reader_end_us_{0};
    const char* last_error_ = "";

    std::atomic<bool> active_{false};
    std::atomic<bool> pending_{false};
    std::atomic<int> pending_minutes_{5};
    std::atomic<bool> stop_{false};
    std::atomic<bool> reader_done_{true};
    std::atomic<bool> headers_ready_{false};
    StreamBufferHandle_t stream_buf_ = nullptr;
    char content_type_[80] = {0};
    std::string url_;
    int minutes_ = 5;
};
