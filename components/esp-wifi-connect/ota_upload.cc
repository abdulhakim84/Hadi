#include "ota_upload.h"

#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sys/param.h>
#include <cstdlib>

#define TAG "OtaUpload"

static std::atomic<bool> s_in_progress{false};
bool WifiOtaInProgress() { return s_in_progress.load(); }

static WifiOtaProgressCb s_progress_cb = nullptr;
void WifiOtaSetProgressCallback(WifiOtaProgressCb cb) { s_progress_cb = cb; }
static void Report(int percent, const char* msg) {
    ESP_LOGI(TAG, "%s (%d%%)", msg, percent);
    if (s_progress_cb) s_progress_cb(percent, msg);
}

esp_err_t WifiOtaUploadHandler(httpd_req_t *req) {
    const esp_partition_t* update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Partisi OTA tidak ditemukan");
        return ESP_FAIL;
    }
    if (req->content_len == 0 || req->content_len > update_partition->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Ukuran file tidak valid / terlalu besar");
        return ESP_FAIL;
    }

    // Jeda scan WiFi berkala (mode AP): scan membuat radio pindah channel sehingga
    // koneksi HP putus/macet di tengah upload.
    struct ScanPauseGuard {
        ScanPauseGuard() { s_in_progress = true; esp_wifi_scan_stop(); }
        ~ScanPauseGuard() { s_in_progress = false; }
    } scan_pause_guard;

    constexpr size_t kBufSize = 4096;
    char* buf = (char*)malloc(kBufSize);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Memori tidak cukup");
        return ESP_FAIL;
    }

    esp_ota_handle_t handle = 0;
    bool begun = false;
    size_t remaining = req->content_len;
    size_t total = 0;
    ESP_LOGI(TAG, "Mulai OTA ke %s (%u byte)", update_partition->label, (unsigned)remaining);
    Report(0, "Menerima firmware");
    int last_report = 0;

    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, MIN(remaining, kBufSize));
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) {
            if (begun) esp_ota_abort(handle);
            free(buf);
            Report(-1, "Upload terputus");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload terputus");
            return ESP_FAIL;
        }

        if (!begun) {
            // Byte pertama firmware ESP selalu 0xE9
            if ((uint8_t)buf[0] != ESP_IMAGE_HEADER_MAGIC) {
                free(buf);
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bukan file firmware (.bin aplikasi) yang valid");
                return ESP_FAIL;
            }
            if (esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &handle) != ESP_OK) {
                free(buf);
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gagal inisialisasi OTA");
                return ESP_FAIL;
            }
            begun = true;
        }

        if (esp_ota_write(handle, buf, n) != ESP_OK) {
            esp_ota_abort(handle);
            free(buf);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gagal menulis ke flash");
            return ESP_FAIL;
        }
        remaining -= n;
        total += n;
        int pct = (int)((uint64_t)total * 100 / req->content_len);
        if (pct >= last_report + 10) {
            last_report = pct - pct % 10;
            Report(pct, "Menulis firmware");
        }
    }
    Report(100, "Validasi firmware");
    free(buf);

    esp_err_t err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end gagal: %s", esp_err_to_name(err));
        Report(-1, "Update gagal");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            err == ESP_ERR_OTA_VALIDATE_FAILED ? "File firmware rusak / tidak valid" : "Gagal validasi firmware");
        return ESP_FAIL;
    }
    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_boot_partition gagal: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gagal set partisi boot");
        return ESP_FAIL;
    }

    Report(100, "Berhasil, restart");
    ESP_LOGI(TAG, "OTA berhasil (%u byte), restart...", (unsigned)total);
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, "OK");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}
