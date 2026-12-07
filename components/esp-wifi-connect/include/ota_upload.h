#pragma once
#include <esp_http_server.h>

// Handler POST /update: terima isi file firmware (.bin) apa adanya (raw body),
// tulis ke partisi OTA berikutnya, set boot, lalu restart.
esp_err_t WifiOtaUploadHandler(httpd_req_t *req);
