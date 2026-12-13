#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <stdint.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Cuaca dari Open-Meteo (gratis, tanpa API key).
// Lokasi bisa diganti dari halaman web (http://<IP-perangkat>/) tanpa compile ulang.
class Weather {
public:
    static Weather& GetInstance();
    void Start();                       // aman dipanggil berkali-kali
    bool IsValid() const { return valid_; }
    int TemperatureC() const { return temp_c_; }
    const char* Description() const;    // teks singkat Indonesia
    uint32_t Version() const { return version_; }  // naik tiap data berubah

    // Cari kota (geocoding Open-Meteo), simpan ke NVS, lalu ambil cuaca baru.
    // Diproses di task cuaca; hasilnya bisa dilihat lewat StatusJson().
    void RequestCity(const std::string& city);
    std::string StatusJson();           // {"name","valid","temp","desc","busy","error"}

private:
    Weather() = default;
    static void Task(void* arg);
    bool Fetch();
    bool Geocode(const std::string& city);
    void LoadLocation();
    void SaveLocation();

    std::atomic<bool> started_{false};
    std::atomic<bool> valid_{false};
    std::atomic<int> temp_c_{0};
    std::atomic<int> code_{0};
    std::atomic<uint32_t> version_{0};

    TaskHandle_t task_ = nullptr;
    std::mutex mutex_;                  // melindungi field di bawah
    std::string pending_city_;
    std::string location_name_;
    std::string error_;
    double lat_ = -6.20;
    double lon_ = 106.85;
    bool busy_ = false;
};
