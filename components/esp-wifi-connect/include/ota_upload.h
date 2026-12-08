#pragma once
#include <esp_http_server.h>

// Handler POST /update: terima isi file firmware (.bin) apa adanya (raw body),
// tulis ke partisi OTA berikutnya, set boot, lalu restart.
esp_err_t WifiOtaUploadHandler(httpd_req_t *req);

// Callback progres (opsional) untuk menampilkan status di layar.
// percent: 0-100, atau -1 jika gagal. msg: teks singkat.
typedef void (*WifiOtaProgressCb)(int percent, const char* msg);
void WifiOtaSetProgressCallback(WifiOtaProgressCb cb);

// true selama upload firmware berlangsung (dipakai untuk menjeda scan WiFi di mode AP)
bool WifiOtaInProgress();
