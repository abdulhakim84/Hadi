#include "web_server.h"
#include "ota_upload.h"
#include "weather.h"
#include "board.h"
#include "oled_display.h"
#include "settings.h"
#include <cJSON.h>

#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>
#include <sys/param.h>
#include <cstring>
#include <cstdio>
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
.chips{display:grid;grid-template-columns:repeat(2,1fr);gap:8px}.chips button{margin:0}.chips button.on{background:#2563eb;color:#fff}button,input{width:100%;padding:12px;margin:8px 0;font-size:16px;box-sizing:border-box}
progress{width:100%;height:20px}
</style></head><body>
<h2>Update Firmware</h2>
<p>Versi saat ini: <b>%VERSION%</b><br>Partisi aktif: <b>%PARTITION%</b><br>Build: <b>%BUILD%</b><br>Restart terakhir: <b>%RESET%</b><br>RAM internal: <b>%HEAP%</b></p>
<input type="file" id="f" accept=".bin">
<button onclick="up()">Upload &amp; Update</button>
<progress id="p" value="0" max="100"></progress>
<p id="s"></p>
<hr>
<h2>Tampilan &amp; Wajah</h2>
<p>Layar standby:</p>
<div class="chips" id="deskBox"></div>
<p>Ekspresi wajah:</p>
<div class="chips" id="faceBox"></div>
<p id="fs"></p>
<hr>
<h2>Lokasi Cuaca</h2>
<p id="loc">Memuat...</p>
<input type="text" id="city" placeholder="Nama kota, mis. Bandung">
<button onclick="setCity()">Simpan Lokasi</button>
<p id="ls"></p>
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
function showLoc(){
  fetch('/weather').then(function(r){return r.json();}).then(function(d){
    var t=d.valid?(d.temp+' C '+d.desc):'belum ada data';
    document.getElementById('loc').textContent='Lokasi: '+d.name+' ('+t+')';
  }).catch(function(){document.getElementById('loc').textContent='Gagal memuat lokasi';});
}
function poll(n){
  setTimeout(function(){
    fetch('/weather').then(function(r){return r.json();}).then(function(d){
      if(d.busy&&n<12){poll(n+1);return;}
      document.getElementById('ls').textContent=d.error?d.error:'Lokasi disimpan: '+d.name;
      showLoc();
    });
  },1500);
}
function setCity(){
  var c=document.getElementById('city').value.trim();
  if(!c){alert('Isi nama kota dulu');return;}
  document.getElementById('ls').textContent='Mencari lokasi...';
  fetch('/weather',{method:'POST',body:JSON.stringify({city:c})}).then(function(){poll(0);});
}
showLoc();
var DESK=[['Jam & Tanggal',1],['Wajah Terus',0]];
var FACES=[['Otomatis','auto'],['Senang','happy'],['Sedih','sad'],['Marah','angry'],['Ngantuk','sleepy'],['Lucu','funny']];
function mk(boxId,items,key){
  var box=document.getElementById(boxId);
  items.forEach(function(it){
    var b=document.createElement('button');
    b.textContent=it[0]; b.dataset.v=it[1];
    b.onclick=function(){
      var o={}; o[key]=it[1];
      fetch('/face',{method:'POST',body:JSON.stringify(o)}).then(function(){loadFace();});
    };
    box.appendChild(b);
  });
}
function loadFace(){
  fetch('/face').then(function(r){return r.json();}).then(function(d){
    Array.prototype.forEach.call(document.getElementById('deskBox').children,function(b){
      b.className=(+b.dataset.v===(d.desk?1:0))?'on':'';});
    Array.prototype.forEach.call(document.getElementById('faceBox').children,function(b){
      b.className=(b.dataset.v===d.face)?'on':'';});
  });
}
mk('deskBox',DESK,'desk'); mk('faceBox',FACES,'face'); loadFace();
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
    replace("%BUILD%", std::string(app->date) + " " + app->time);
    {
        const char* reason = "tidak diketahui";
        switch (esp_reset_reason()) {
            case ESP_RST_POWERON:   reason = "dinyalakan (power on)"; break;
            case ESP_RST_SW:        reason = "restart software (esp_restart / OTA)"; break;
            case ESP_RST_PANIC:     reason = "CRASH (panic)"; break;
            case ESP_RST_INT_WDT:   reason = "CRASH (watchdog interrupt)"; break;
            case ESP_RST_TASK_WDT:  reason = "CRASH (watchdog task)"; break;
            case ESP_RST_WDT:       reason = "CRASH (watchdog)"; break;
            case ESP_RST_BROWNOUT:  reason = "BROWNOUT (daya kurang)"; break;
            case ESP_RST_DEEPSLEEP: reason = "bangun dari deep sleep"; break;
            case ESP_RST_EXT:       reason = "reset tombol/pin"; break;
            default: break;
        }
        replace("%RESET%", reason);
        char heap[96];
        snprintf(heap, sizeof(heap), "bebas %u KB, terendah %u KB, blok terbesar %u KB",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
        replace("%HEAP%", heap);
    }

    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, html.c_str(), html.size());
}

static OledDisplay* GetOled() {
    return dynamic_cast<OledDisplay*>(Board::GetInstance().GetDisplay());
}

static esp_err_t face_get_handler(httpd_req_t* req) {
    if (!CheckAuth(req)) return ESP_OK;
    auto* oled = GetOled();
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"face\":\"%s\",\"desk\":%s}",
             oled ? oled->FaceModeName() : "auto",
             (oled == nullptr || oled->IsDeskEnabled()) ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

// Terima {"face":"happy"} dan/atau {"desk":true|false}
static esp_err_t face_post_handler(httpd_req_t* req) {
    if (!CheckAuth(req)) return ESP_OK;
    auto* oled = GetOled();
    if (oled == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Layar ini tidak mendukung ekspresi wajah");
        return ESP_FAIL;
    }
    if (req->content_len == 0 || req->content_len > 128) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Data tidak valid");
        return ESP_FAIL;
    }
    char buf[132];
    size_t got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gagal membaca data");
            return ESP_FAIL;
        }
        got += n;
    }
    buf[got] = '\0';

    cJSON* root = cJSON_Parse(buf);
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "JSON tidak valid");
        return ESP_FAIL;
    }
    cJSON* face = cJSON_GetObjectItem(root, "face");
    cJSON* desk = cJSON_GetObjectItem(root, "desk");
    if (cJSON_IsString(face)) {
        const char* f = face->valuestring;
        bool is_auto = strcmp(f, "auto") == 0;
        if (is_auto) f = "neutral";   // neutral = buka kunci, ekspresi kembali otomatis
        if (oled->SetFaceMode(f)) {
            Settings settings("display", true);
            settings.SetString("face", face->valuestring);
        }
    }
    if (cJSON_IsNumber(desk) || cJSON_IsBool(desk)) {
        bool on = cJSON_IsBool(desk) ? cJSON_IsTrue(desk) : desk->valueint != 0;
        oled->SetDeskEnabled(on);
        Settings settings("display", true);
        settings.SetInt("desk", on ? 1 : 0);
    }
    cJSON_Delete(root);
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
}

static esp_err_t weather_get_handler(httpd_req_t* req) {
    if (!CheckAuth(req)) return ESP_OK;
    std::string json = Weather::GetInstance().StatusJson();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json.c_str(), json.size());
}

// Terima {"city":"Bandung"}; pencarian dilakukan di task cuaca (tidak memblokir server)
static esp_err_t weather_post_handler(httpd_req_t* req) {
    if (!CheckAuth(req)) return ESP_OK;
    if (req->content_len == 0 || req->content_len > 256) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Data tidak valid");
        return ESP_FAIL;
    }
    char buf[260];
    size_t got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Gagal membaca data");
            return ESP_FAIL;
        }
        got += n;
    }
    buf[got] = '\0';

    cJSON* root = cJSON_Parse(buf);
    cJSON* city = root ? cJSON_GetObjectItem(root, "city") : nullptr;
    if (!cJSON_IsString(city) || strlen(city->valuestring) == 0 || strlen(city->valuestring) > 60) {
        if (root) cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Nama kota tidak valid");
        return ESP_FAIL;
    }
    Weather::GetInstance().RequestCity(city->valuestring);
    cJSON_Delete(root);
    httpd_resp_sendstr(req, "OK");
    return ESP_OK;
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
    config.max_uri_handlers = 12;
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
    httpd_uri_t weather_get_uri = {.uri = "/weather", .method = HTTP_GET, .handler = weather_get_handler, .user_ctx = NULL};
    httpd_uri_t weather_post_uri = {.uri = "/weather", .method = HTTP_POST, .handler = weather_post_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_, &weather_get_uri);
    httpd_register_uri_handler(server_, &weather_post_uri);
    httpd_uri_t face_get_uri = {.uri = "/face", .method = HTTP_GET, .handler = face_get_handler, .user_ctx = NULL};
    httpd_uri_t face_post_uri = {.uri = "/face", .method = HTTP_POST, .handler = face_post_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server_, &face_get_uri);
    httpd_register_uri_handler(server_, &face_post_uri);
    ESP_LOGI(TAG, "Web OTA aktif di port %d", config.server_port);
}

void WebServer::Stop() {
    if (server_) {
        httpd_stop(server_);
        server_ = nullptr;
    }
}
