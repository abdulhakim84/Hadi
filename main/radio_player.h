#ifndef RADIO_PLAYER_H
#define RADIO_PLAYER_H

#include <atomic>
#include <cstdint>

// Pemutar radio internet (stream MP3 lewat HTTP).
class RadioPlayer {
public:
    static RadioPlayer& GetInstance() {
        static RadioPlayer instance;
        return instance;
    }

    // Minta radio diputar setelah AI selesai bicara (perangkat kembali Idle)
    void Request() { pending_ = true; }
    void CancelRequest() { pending_ = false; }
    bool IsPending() const { return pending_; }
    bool IsPlaying() const { return playing_; }

    // Dipanggil dari main task
    void StartIfPending();
    void Stop();

private:
    RadioPlayer() = default;
    static void TaskEntry(void* arg);
    void Run(uint32_t generation);
    // Mengembalikan true jika sempat ada audio yang diputar
    bool PlayOnce(uint32_t generation, int64_t& deadline_us);
    bool Active(uint32_t generation) const { return generation_ == generation; }

    std::atomic<bool> pending_{false};
    std::atomic<bool> playing_{false};
    std::atomic<uint32_t> generation_{0};
};

#endif
