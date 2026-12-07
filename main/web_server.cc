#include "web_server.h"
#include "ota_upload.h"

#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>
#include <sys/param.h>
#include <cstring>
#include <string>

#define TAG "WebServer"

// Login halaman OTA (HTTP Basic). GANTI password ini sebelum build!
#define WEB_OTA_USER "admin"
#define WEB_OTA_PASS "hadi1234"

static const char kIndexHtml[] = R"HTML(<!DOCTYPE html>
<html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Update Firmware</title>
<style>
body{font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 16px}
button,input{width:100%;padding:12px;margin:8px 0;font-size:16px;box-sizing:border-box}
progress{width:100%;height:20px}
</style></head><body>
<h2>Update Firmware</h2>
<p>Versi saat ini: <b>%VERSION%</b><br>Partisi aktif: <b>%PARTITION%</b></p>
<input type="file" id="f" accept=".bin">
<button onclick="up()">Upload &amp; Update</button>
<progress id="p" value="0" max="100"></progress>
<p id="s"></p>
<script>
function up(){
  var f=document.getElementById('f').files[0];
  if(!f){alert('Pilih file .bin dulu');return;}
  var x=new XMLHttpRequest(),s=document.getElementById('s'),p=document.getElementById('p');
  x.open('POST','/update');
  x.upload.onprogress=function(e){if(e.lengthComputable){p.value=e.loaded*100/e.total;s.textContent=Math.round(e.loaded*100/e.total)+'%';}};
  x.onload=function(){s.textContent=x.status==200?'Berhasil! Perangkat restart, tunggu ~20 detik.':'Gagal: '+x.responseText;};
  x.onerror=function(){s.textContent='Koneksi terputus (jika 100% mungkin sudah restart, cek perangkat).';};
  x.send(f);
}
</script></body></html>)HTML";

static bool CheckAuth(httpd_req_t* req) {
    char hdr[160];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        strncmp(hdr, "Basic ", 6) == 0) {
        const char* cred = WEB_OTA_USER ":" WEB_OTA_PASS;
        unsigned char expect[128];
        size_t olen = 0;
        if (mbedtls_base64_encode(expect, sizeof(expect) - 1, &olen,
                                  (const unsigned char*)cred, strlen(cred)) == 0) {
            expect[olen] = 0;
            if (strcmp(hdr + 6, (const char*)expect) == 0) return true;
        }
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"Firmware\"");
    httpd_resp_send(req, "Login diperlukan", HTTPD_RESP_USE_STRLEN);
    return false;
}

static esp_err_t index_get_handler(httpd_req_t* req) {
    if (!CheckAuth(req)) return ESP_OK;

    auto app = esp_app_get_description();
    auto running = esp_ota_get_running_partition();
    std::string html = kIndexHtml;
    auto replace = [&](const char* key, const std::string& val) {
        auto pos = html.find(key);
        if (pos != std::string::npos) html.replace(pos, strlen(key), val);
    };
    replace("%VERSION%", app->version);
    replace("%PARTITION%", running ? running->label : "?");

    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, html.c_str(), html.size());
}

static esp_err_t ota_update_post_handler(httpd_req_t* req) {
    if (!CheckAuth(req)) return ESP_OK;
    return WifiOtaUploadHandler(req);  // handler bersama dari component esp-wifi-connect
}

WebServer& WebServer::GetInstance() {
    static WebServer instance;
    return instance;
}

void WebServer::Start() {
    if (server_ != nullptr) return;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.recv_wait_timeout = 30;  // upload file besar butuh timeout lebih longgar
    config.lru_purge_enable = true;

    if (httpd_start(&server_, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Gagal start web server");
        server_ = nullptr;
        return;
    }

    httpd_uri_t index_uri = {.uri = "/", .method = HTTP_GET, .handler = index_get_handler, .user_ctx = NULL};
    httpd_uri_t ota_uri = {.uri = "/update", .method = HTTP_POST, .handler = ota_update_post_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_, &index_uri);
    httpd_register_uri_handler(server_, &ota_uri);
    ESP_LOGI(TAG, "Web OTA aktif di port %d", config.server_port);
}

void WebServer::Stop() {
    if (server_) {
        httpd_stop(server_);
        server_ = nullptr;
    }
}
