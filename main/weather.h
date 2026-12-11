#pragma once
#include <atomic>
#include <stdint.h>

// Cuaca sederhana dari Open-Meteo (gratis, tanpa API key).
// Ubah koordinat kota di weather.cc (WEATHER_LATITUDE / WEATHER_LONGITUDE).
class Weather {
public:
    static Weather& GetInstance();
    void Start();                       // aman dipanggil berkali-kali
    bool IsValid() const { return valid_; }
    int TemperatureC() const { return temp_c_; }
    const char* Description() const;    // teks singkat Indonesia
    uint32_t Version() const { return version_; }  // naik tiap data diperbarui

private:
    Weather() = default;
    static void Task(void* arg);
    bool Fetch();

    std::atomic<bool> started_{false};
    std::atomic<bool> valid_{false};
    std::atomic<int> temp_c_{0};
    std::atomic<int> code_{0};
    std::atomic<uint32_t> version_{0};
};
