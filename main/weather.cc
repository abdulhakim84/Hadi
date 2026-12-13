#include "weather.h"

#include <cJSON.h>
#include <esp_log.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "board.h"
#include "settings.h"

#define TAG "Weather"

// Lokasi awal (dipakai sampai kamu menyimpan kota dari halaman web)
#define DEFAULT_LATITUDE  -6.20
#define DEFAULT_LONGITUDE 106.85
#define DEFAULT_LOCATION_NAME "Jakarta"

#define WEATHER_REFRESH_MS (30 * 60 * 1000)   // perbarui tiap 30 menit
#define WEATHER_RETRY_MS   (2 * 60 * 1000)    // ulangi tiap 2 menit jika gagal

Weather& Weather::GetInstance() {
    static Weather instance;
    return instance;
}

void Weather::LoadLocation() {
    Settings settings("weather", false);
    std::string lat = settings.GetString("lat", "");
    std::string lon = settings.GetString("lon", "");
    std::string name = settings.GetString("name", "");
    std::lock_guard<std::mutex> lock(mutex_);
    if (!lat.empty() && !lon.empty()) {
        lat_ = atof(lat.c_str());
        lon_ = atof(lon.c_str());
        location_name_ = name;
    } else {
        lat_ = DEFAULT_LATITUDE;
        lon_ = DEFAULT_LONGITUDE;
        location_name_ = DEFAULT_LOCATION_NAME;
    }
}

void Weather::SaveLocation() {
    char lat[24], lon[24];
    std::string name;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snprintf(lat, sizeof(lat), "%.4f", lat_);
        snprintf(lon, sizeof(lon), "%.4f", lon_);
        name = location_name_;
    }
    Settings settings("weather", true);
    settings.SetString("lat", lat);
    settings.SetString("lon", lon);
    settings.SetString("name", name);
}

void Weather::Start() {
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) return;
    LoadLocation();
    xTaskCreate(Task, "weather", 6144, this, 2, &task_);
}

// Kode cuaca WMO -> teks singkat (muat di layar 128px)
const char* Weather::Description() const {
    int c = code_;
    if (c == 0 || c == 1) return "Cerah";
    if (c == 2 || c == 3) return "Berawan";
    if (c == 45 || c == 48) return "Berkabut";
    if (c >= 51 && c <= 57) return "Gerimis";
    if ((c >= 61 && c <= 67) || (c >= 80 && c <= 82)) return "Hujan";
    if (c >= 71 && c <= 77) return "Salju";
    if (c >= 95) return "Petir";
    return "";
}

static std::string UrlEncode(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

void Weather::RequestCity(const std::string& city) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_city_ = city;
        busy_ = true;
        error_.clear();
    }
    if (task_) xTaskNotifyGive(task_);
}

// Cari koordinat kota lewat geocoding Open-Meteo
bool Weather::Geocode(const std::string& city) {
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    std::string url = "https://geocoding-api.open-meteo.com/v1/search?name=" + UrlEncode(city) +
                      "&count=1&language=id&format=json";
    if (!http->Open("GET", url)) {
        ESP_LOGW(TAG, "Geocoding: gagal membuka koneksi");
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = "Gagal menghubungi layanan lokasi";
        return false;
    }
    if (http->GetStatusCode() != 200) {
        ESP_LOGW(TAG, "Geocoding status: %d", http->GetStatusCode());
        http->Close();
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = "Layanan lokasi error";
        return false;
    }
    std::string body = http->ReadAll();
    http->Close();

    cJSON* root = cJSON_Parse(body.c_str());
    bool ok = false;
    if (root) {
        cJSON* results = cJSON_GetObjectItem(root, "results");
        cJSON* first = cJSON_IsArray(results) ? cJSON_GetArrayItem(results, 0) : nullptr;
        if (first) {
            cJSON* lat = cJSON_GetObjectItem(first, "latitude");
            cJSON* lon = cJSON_GetObjectItem(first, "longitude");
            cJSON* name = cJSON_GetObjectItem(first, "name");
            cJSON* country = cJSON_GetObjectItem(first, "country");
            if (cJSON_IsNumber(lat) && cJSON_IsNumber(lon)) {
                std::string label = cJSON_IsString(name) ? name->valuestring : city;
                if (cJSON_IsString(country)) {
                    label += ", ";
                    label += country->valuestring;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    lat_ = lat->valuedouble;
                    lon_ = lon->valuedouble;
                    location_name_ = label;
                }
                SaveLocation();
                valid_ = false;   // data lama milik lokasi sebelumnya: sembunyikan sampai data baru
                version_++;
                ok = true;
                ESP_LOGI(TAG, "Lokasi baru: %s (%.4f, %.4f)", label.c_str(), lat->valuedouble, lon->valuedouble);
            }
        }
        cJSON_Delete(root);
    }
    if (!ok) {
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = "Kota tidak ditemukan";
    }
    return ok;
}

bool Weather::Fetch() {
    double lat, lon;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lat = lat_;
        lon = lon_;
    }
    char url[200];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,weather_code&timezone=auto", lat, lon);

    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (!http->Open("GET", url)) {
        ESP_LOGW(TAG, "Gagal membuka koneksi cuaca");
        return false;
    }
    if (http->GetStatusCode() != 200) {
        ESP_LOGW(TAG, "Status cuaca: %d", http->GetStatusCode());
        http->Close();
        return false;
    }
    std::string body = http->ReadAll();
    http->Close();

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) return false;
    bool ok = false;
    cJSON* cur = cJSON_GetObjectItem(root, "current");
    if (cJSON_IsObject(cur)) {
        cJSON* t = cJSON_GetObjectItem(cur, "temperature_2m");
        cJSON* c = cJSON_GetObjectItem(cur, "weather_code");
        if (cJSON_IsNumber(t) && cJSON_IsNumber(c)) {
            temp_c_ = (int)lround(t->valuedouble);
            code_ = c->valueint;
            valid_ = true;
            version_++;
            ok = true;
            ESP_LOGI(TAG, "Cuaca: %dC kode %d", (int)temp_c_, (int)code_);
        }
    }
    cJSON_Delete(root);
    return ok;
}

std::string Weather::StatusJson() {
    cJSON* o = cJSON_CreateObject();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cJSON_AddStringToObject(o, "name", location_name_.c_str());
        cJSON_AddBoolToObject(o, "busy", busy_);
        cJSON_AddStringToObject(o, "error", error_.c_str());
    }
    cJSON_AddBoolToObject(o, "valid", valid_);
    cJSON_AddNumberToObject(o, "temp", temp_c_);
    cJSON_AddStringToObject(o, "desc", Description());
    char* s = cJSON_PrintUnformatted(o);
    std::string out = s ? s : "{}";
    if (s) cJSON_free(s);
    cJSON_Delete(o);
    return out;
}

void Weather::Task(void* arg) {
    auto* self = static_cast<Weather*>(arg);
    vTaskDelay(pdMS_TO_TICKS(5000));  // tunggu jaringan/DNS siap
    uint32_t wait_ms = 0;             // pengambilan pertama langsung
    for (;;) {
        // Tunggu jadwal berikutnya, atau bangun lebih cepat jika kota diganti dari web
        if (wait_ms > 0) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));

        std::string city;
        {
            std::lock_guard<std::mutex> lock(self->mutex_);
            city = self->pending_city_;
            self->pending_city_.clear();
        }
        if (!city.empty()) self->Geocode(city);

        bool ok = self->Fetch();
        {
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->busy_ = false;
        }
        wait_ms = ok ? WEATHER_REFRESH_MS : WEATHER_RETRY_MS;
    }
}
