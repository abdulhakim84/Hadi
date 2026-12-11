#include "weather.h"

#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>
#include <stdio.h>

#include "board.h"

#define TAG "Weather"

// === GANTI sesuai kota kamu (default: Jakarta) ===
#define WEATHER_LATITUDE  "-6.20"
#define WEATHER_LONGITUDE "106.85"

#define WEATHER_REFRESH_MS 30 * 60 * 1000   // perbarui tiap 30 menit
#define WEATHER_RETRY_MS   2 * 60 * 1000    // ulangi tiap 2 menit jika gagal

Weather& Weather::GetInstance() {
    static Weather instance;
    return instance;
}

void Weather::Start() {
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) return;
    xTaskCreate(Task, "weather", 6144, this, 2, nullptr);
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

bool Weather::Fetch() {
    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    const char* url =
        "https://api.open-meteo.com/v1/forecast?latitude=" WEATHER_LATITUDE
        "&longitude=" WEATHER_LONGITUDE "&current=temperature_2m,weather_code&timezone=auto";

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

void Weather::Task(void* arg) {
    auto* self = static_cast<Weather*>(arg);
    vTaskDelay(pdMS_TO_TICKS(5000));  // tunggu jaringan/DNS siap
    for (;;) {
        bool ok = self->Fetch();
        vTaskDelay(pdMS_TO_TICKS(ok ? WEATHER_REFRESH_MS : WEATHER_RETRY_MS));
    }
}
