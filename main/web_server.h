#pragma once
#include <esp_http_server.h>

// Server OTA lokal: buka http://<IP-perangkat>/ dari HP/PC (satu WiFi),
// pilih file firmware .bin (xiaozhi.bin / app .bin dari build/), lalu upload.
class WebServer {
public:
    static WebServer& GetInstance();
    void Start();
    void Stop();
    bool IsRunning() const { return server_ != nullptr; }

private:
    WebServer() = default;
    httpd_handle_t server_ = nullptr;
};
