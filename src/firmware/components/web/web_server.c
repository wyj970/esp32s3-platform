#include "web_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "otamgr.h"
#include "esp_timer.h"
#include "appstore.h"
#include "svc.h"
#include "wifi_manager.h"

static const char *TAG = "web";

#define PLATFORM_VERSION "0.1.0"

static httpd_handle_t s_server;

static const char INDEX_HTML[] =
    "<!doctype html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ESP32-S3 Platform</title>"
    "<style>body{font-family:system-ui,sans-serif;max-width:640px;margin:20px auto;padding:0 14px;background:#f5f6f8;color:#222}"
    "h1{font-size:22px}card,section{display:block;background:#fff;border-radius:10px;padding:14px 16px;margin:12px 0;box-shadow:0 1px 3px #0002}"
    "input{width:100%;box-sizing:border-box;padding:8px;margin:6px 0 10px;border:1px solid #ccc;border-radius:6px}"
    "button{padding:8px 18px;border:0;border-radius:6px;background:#2563eb;color:#fff;font-size:15px}"
    "pre{background:#0f172a;color:#d1e7ff;padding:10px;border-radius:8px;overflow:auto;font-size:12px}"
    "table{width:100%;border-collapse:collapse;font-size:13px}td{padding:3px 0;border-bottom:1px solid #eee}"
    ".ok{color:#16a34a}.bad{color:#dc2626}a{color:#2563eb}</style></head><body>"
    "<h1>ESP32-S3 Platform <small style=\"font-size:12px;color:#888\">v" PLATFORM_VERSION "</small></h1>"
    "<section><b>WiFi 配网</b><form onsubmit=\"return setWifi()\">"
    "SSID<br><input id=\"ssid\" autocomplete=\"off\" placeholder=\"WiFi 名称\">"
    "密码<br><input id=\"pass\" type=\"password\" placeholder=\"留空表示开放网络\">"
    "<button type=\"submit\">连接并保存</button></form>"
    "<div id=\"wmsg\" style=\"font-size:13px;margin-top:6px\"></div></section>"
    "<section><b>设备状态</b><div id=\"status\">加载中...</div></section>"
    "<section><b>应用商店</b> <a href=\"/store\">打开设备商店 →</a></section>"
    "<section><b>SSH</b> <span style=\"font-size:13px;color:#555\">端口 22，用户名任意，密码为设备 SSH 密码（默认 esp32s3，请尽快用 <code>passwd</code> 修改）</span></section>"
    "<script>"
    "function esc(s){return String(s==null?'':s).replace(/[&<>]/g,function(c){return {'&':'&amp;','<':'&lt;','>':'&gt;'}[c]})}"
    "async function refresh(){try{let r=await fetch('/api/status');let j=await r.json();"
    "let w=j.wifi;document.getElementById('status').innerHTML='<table>'"
    "+'<tr><td>固件版本</td><td>'+esc(j.version)+'</td></tr>'"
    "+'<tr><td>运行时间</td><td>'+j.uptime+' 秒</td></tr>'"
    "+'<tr><td>空闲内存</td><td>'+(j.heap/1024).toFixed(0)+' KB</td></tr>'"
    "+'<tr><td>WiFi 状态</td><td class=\"'+(w.status==='connected'?'ok':'bad')+'\">'+esc(w.status)+'</td></tr>'"
    "+'<tr><td>STA IP</td><td>'+esc(w.ip||'-')+'</td></tr>'"
    "+'<tr><td>已连接 SSID</td><td>'+esc(w.ssid||'-')+'</td></tr>'"
    "+'<tr><td>配网热点</td><td>'+(w.ap?esc(w.ap_ssid)+' (http://192.168.4.1)':'-')+'</td></tr>'"
    "+'<tr><td>服务</td><td>'+j.services.map(function(s){return esc(s.name)+':'+(s.running?'<span class=ok>on</span>':'<span class=bad>off</span>')}).join(' ')+'</td></tr>'"
    "+'</table>' }catch(e){document.getElementById('status').textContent='状态获取失败 '+e}}"
    "async function setWifi(){let ssid=document.getElementById('ssid').value;let pass=document.getElementById('pass').value;"
    "let body='ssid='+encodeURIComponent(ssid)+'&pass='+encodeURIComponent(pass);"
    "let r=await fetch('/api/wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body});"
    "let j=await r.json();document.getElementById('wmsg').textContent=j.ok?'已保存，正在连接 '+ssid:'失败: '+(j.error||'unknown');"
    "setTimeout(refresh,1500);return false}"
    "refresh();setInterval(refresh,3000);"
    "</script></body></html>";

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t api_status_get(httpd_req_t *req)
{
    char body[2048];
    char ip[16] = "", ssid[33] = "", ap_ssid[33] = "";
    netcfg_get_ip(ip, sizeof(ip));
    netcfg_get_sta_ssid(ssid, sizeof(ssid));
    netcfg_get_ap_ssid(ap_ssid, sizeof(ap_ssid));
    int64_t uptime_s = esp_timer_get_time() / 1000000;
    const esp_partition_t *run_part = esp_ota_get_running_partition();
    int off = snprintf(body, sizeof(body),
                       "{\"version\":\"%s\",\"uptime\":%lld,\"heap\":%u,\"ota\":\"%s\","
                       "\"wifi\":{\"status\":\"%s\",\"ip\":\"%s\",\"ssid\":\"%s\","
                       "\"rssi\":%d,\"ap\":%s,\"ap_ssid\":\"%s\"},\"services\":[",
                       PLATFORM_VERSION, (long long)uptime_s, (unsigned)esp_get_free_heap_size(),
                       run_part ? run_part->label : "?", netcfg_status_str(), ip, ssid,
                       netcfg_get_rssi(), netcfg_ap_active() ? "true" : "false", ap_ssid);
    for (int i = 0; i < svc_count() && off < (int)sizeof(body) - 128; i++) {
        const svc_desc_t *d = svc_get(i);
        off += snprintf(body + off, sizeof(body) - off, "%s{\"name\":\"%s\",\"running\":%s}",
                        i ? "," : "", d->name, svc_is_running(d->name) ? "true" : "false");
    }
    snprintf(body + off, sizeof(body) - off, "]}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static void url_decode(char *s)
{
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '+') {
            *o++ = ' ';
        } else if (*p == '%' && p[1] && p[2]) {
            char hex[3] = {p[1], p[2], 0};
            *o++ = (char)strtol(hex, NULL, 16);
            p += 2;
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

static esp_err_t api_wifi_post(httpd_req_t *req)
{
    char body[384];
    int n = req->content_len;
    if (n <= 0 || n >= (int)sizeof(body)) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"bad body\"}");
    }
    int r = httpd_req_recv(req, body, n);
    if (r != n) {
        return ESP_FAIL;
    }
    body[n] = 0;
    char ssid[33] = "", pass[65] = "";
    char val[96];
    if (httpd_query_key_value(body, "ssid", val, sizeof(val)) == ESP_OK) {
        url_decode(val);
        strlcpy(ssid, val, sizeof(ssid));
    }
    if (httpd_query_key_value(body, "pass", val, sizeof(val)) == ESP_OK) {
        url_decode(val);
        strlcpy(pass, val, sizeof(pass));
    }
    httpd_resp_set_type(req, "application/json");
    if (!ssid[0]) {
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"empty ssid\"}");
    }
    esp_err_t err = netcfg_connect(ssid, pass, true);
    if (err != ESP_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "{\"ok\":false,\"error\":\"%s\"}", esp_err_to_name(err));
        return httpd_resp_sendstr(req, msg);
    }
    ESP_LOGI(TAG, "wifi credentials updated via web: %s", ssid);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static const char STORE_HTML[] =
    "<!doctype html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ESP32-S3 应用商店</title>"
    "<style>body{font-family:system-ui,sans-serif;max-width:720px;margin:20px auto;padding:0 14px;background:#f5f6f8;color:#222}"
    "h1{font-size:22px}.card{background:#fff;border-radius:10px;padding:12px 14px;margin:10px 0;box-shadow:0 1px 3px #0002}"
    ".row{display:flex;justify-content:space-between;align-items:center;gap:10px;flex-wrap:wrap}"
    "button{padding:6px 14px;border:0;border-radius:6px;background:#2563eb;color:#fff;cursor:pointer}"
    "button.del{background:#dc2626}button.gray{background:#6b7280}small{color:#666}"
    "a{color:#2563eb}#msg{font-size:13px;color:#333;min-height:18px}</style></head><body>"
    "<h1>ESP32-S3 应用商店 <small style=\"font-size:12px\"><a href=\"/\">← 设备首页</a></small></h1>"
    "<div class=\"row\"><button class=\"gray\" onclick=\"upd()\">刷新仓库索引 (pkg update)</button><span id=\"msg\"></span></div>"
    "<div id=\"pkgs\">加载中...</div><h2 style=\"font-size:17px\">已安装</h2><div id=\"inst\">-</div>"
    "<script>"
    "function esc(s){return String(s==null?'':s).replace(/[&<>]/g,function(c){return {'&':'&amp;','<':'&lt;','>':'&gt;'}[c]})}"
    "function post(u){return fetch(u,{method:'POST'}).then(r=>r.json())}"
    "async function load(){let r=await fetch('/api/store');let j=await r.json();"
    "let p=j.packages||[];document.getElementById('pkgs').innerHTML=p.length?p.map(function(x){"
    "let b=x.installed?('<button class=del onclick=\"rem(\\''+esc(x.name)+'\\')\">卸载</button>'+(x.installed!==x.version?' <button onclick=\"inst(\\''+esc(x.name)+'\\')\">升级</button>':'')):('<button onclick=\"inst(\\''+esc(x.name)+'\\')\">安装</button>');"
    "return '<div class=card><div class=row><b>'+esc(x.name)+' <small>v'+esc(x.version)+'</small></b>'+b+'</div><div>'+esc(x.description)+'</div><small>'+esc(x.author)+' · 权限: '+esc(x.permissions||'-')+' · 已装: '+esc(x.installed||'无')+'</small></div>'"
    "}).join(''):'<div class=card>仓库为空或尚未更新索引</div>';"
    "let i=j.installed||[];document.getElementById('inst').innerHTML=i.length?i.map(function(x){"
    "return '<div class=card><div class=row><b>'+esc(x.name)+' <small>v'+esc(x.version)+'</small></b><button class=del onclick=\"rem(\\''+esc(x.name)+'\\')\">卸载</button></div><small>'+esc(x.description)+(x.autostart?' · 自启':'')+'</small></div>'"
    "}).join(''):'<div class=card>暂无</div>'}"
    "async function upd(){document.getElementById('msg').textContent='更新中...';let r=await post('/api/pkg/update');document.getElementById('msg').textContent=r.msg||'';load()}"
    "async function inst(n){document.getElementById('msg').textContent='安装 '+n+' 中...';let r=await post('/api/pkg/install?name='+encodeURIComponent(n));document.getElementById('msg').textContent=r.msg||'';load()}"
    "async function rem(n){if(!confirm('卸载 '+n+' ?'))return;document.getElementById('msg').textContent='卸载中...';let r=await post('/api/pkg/remove?name='+encodeURIComponent(n));document.getElementById('msg').textContent=r.msg||'';load()}"
    "load();</script></body></html>";

static esp_err_t store_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, STORE_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t api_store_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, appstore_store_json());
}

static esp_err_t send_json_result(httpd_req_t *req, bool ok, const char *msg)
{
    char out[256];
    char clean[180];
    size_t j = 0;
    for (size_t i = 0; msg && msg[i] && j < sizeof(clean) - 2; i++) {
        char c = msg[i];
        if (c == '"' || c == '\\') continue;
        if (c == '\n' || c == '\r') c = ' ';
        clean[j++] = c;
    }
    clean[j] = 0;
    snprintf(out, sizeof(out), "{\"ok\":%s,\"msg\":\"%s\"}", ok ? "true" : "false", clean);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static void get_query_name(httpd_req_t *req, char *out, size_t cap)
{
    out[0] = 0;
    char q[128];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return;
    httpd_query_key_value(q, "name", out, cap);
    url_decode(out);
}

static esp_err_t api_pkg_update_post(httpd_req_t *req)
{
    char err[128] = "";
    esp_err_t e = appstore_repo_update(err, sizeof(err));
    return send_json_result(req, e == ESP_OK, e == ESP_OK ? "仓库索引已更新" : err);
}

static esp_err_t api_pkg_install_post(httpd_req_t *req)
{
    char name[48] = "", err[128] = "";
    get_query_name(req, name, sizeof(name));
    if (!name[0]) return send_json_result(req, false, "missing name");
    esp_err_t e = appstore_install(name, err, sizeof(err));
    return send_json_result(req, e == ESP_OK, err);
}

static esp_err_t api_pkg_remove_post(httpd_req_t *req)
{
    char name[48] = "", err[128] = "";
    get_query_name(req, name, sizeof(name));
    if (!name[0]) return send_json_result(req, false, "missing name");
    esp_err_t e = appstore_remove(name, err, sizeof(err));
    return send_json_result(req, e == ESP_OK, err);
}

static esp_err_t api_ota_post(httpd_req_t *req)
{
    char url[256] = "", err[128] = "", q[320];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "url", url, sizeof(url));
        url_decode(url);
    }
    if (!url[0]) {
        return send_json_result(req, false, "missing url");
    }
    ESP_LOGI(TAG, "OTA via web: %s", url);
    esp_err_t e = otamgr_update_from_url(url, NULL, NULL, err, sizeof(err));
    return send_json_result(req, e == ESP_OK, e == ESP_OK ? "OTA written; reboot to apply" : err);
}

static esp_err_t web_svc_start(void)
{
    if (s_server) {
        return ESP_OK;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 16384;
    cfg.max_uri_handlers = 16;
    cfg.lru_purge_enable = true;
    cfg.server_port = 80;
    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }
    static const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = index_get},
        {.uri = "/store", .method = HTTP_GET, .handler = store_get},
        {.uri = "/api/status", .method = HTTP_GET, .handler = api_status_get},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = api_wifi_post},
        {.uri = "/api/store", .method = HTTP_GET, .handler = api_store_get},
        {.uri = "/api/pkg/update", .method = HTTP_POST, .handler = api_pkg_update_post},
        {.uri = "/api/pkg/install", .method = HTTP_POST, .handler = api_pkg_install_post},
        {.uri = "/api/pkg/remove", .method = HTTP_POST, .handler = api_pkg_remove_post},
        {.uri = "/api/ota", .method = HTTP_POST, .handler = api_ota_post},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }
    ESP_LOGI(TAG, "httpd started on :80");
    return ESP_OK;
}

static esp_err_t web_svc_stop(void)
{
    if (!s_server) {
        return ESP_OK;
    }
    httpd_stop(s_server);
    s_server = NULL;
    return ESP_OK;
}

bool web_is_running(void)
{
    return s_server != NULL;
}

esp_err_t web_init(void)
{
    static const svc_desc_t d = {
        .name = "httpd",
        .desc = "Device web UI / provisioning / store",
        .start = web_svc_start,
        .stop = web_svc_stop,
        .is_running = web_is_running,
        .default_enabled = true,
        .order = 20,
    };
    return svc_register(&d);
}
