#include "web_server.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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
    "<section><b>文件管理</b> <a href=\"/files\">打开网页文件管理（上传/下载 /storage /apps）→</a></section>"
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

/* ------------------------------------------------------------------ */
/* Web file manager: /files + /api/fs endpoints (only /, /storage, /apps) */
/* ------------------------------------------------------------------ */

static bool fs_path_ok(const char *p)
{
    if (!p || !p[0] || strlen(p) > 180) return false;
    if (strcmp(p, "/") == 0) return true;
    bool under_storage = (strncmp(p, "/storage", 8) == 0) && (p[8] == 0 || p[8] == '/');
    bool under_apps = (strncmp(p, "/apps", 5) == 0) && (p[5] == 0 || p[5] == '/');
    if (!under_storage && !under_apps) return false;
    if (strstr(p, "..") != NULL) return false;
    return true;
}

static int fs_query_path(httpd_req_t *req, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    char q[320];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return -1;
    if (httpd_query_key_value(q, key, out, cap) != ESP_OK) {
        out[0] = 0;
        return -1;
    }
    url_decode(out);
    return 0;
}

static bool fs_join_safe(const char *dir, const char *name, char *out, size_t cap)
{
    if (!name || !name[0] || strchr(name, '/') || strstr(name, "..") != NULL) return false;
    if (strcmp(dir, "/") == 0) {
        snprintf(out, cap, "/%s", name);
    } else {
        snprintf(out, cap, "%s/%s", dir, name);
        if (strlen(dir) + strlen(name) + 2 > cap) return false;
    }
    if (!fs_path_ok(out)) return false;
    struct stat st;
    if (stat(out, &st) == 0) return false; /* refuse overwrite */
    return true;
}

static const char FILES_HTML[] =
    "<!doctype html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>ESP32-S3 文件管理</title>"
    "<style>body{font-family:system-ui,sans-serif;max-width:820px;margin:16px auto;padding:0 12px;background:#f5f6f8;color:#222}"
    "section{background:#fff;border-radius:10px;padding:12px 14px;margin:10px 0;box-shadow:0 1px 3px #0002}"
    "button{padding:6px 12px;border:0;border-radius:6px;background:#2563eb;color:#fff;cursor:pointer;margin:2px}"
    "button.gray{background:#6b7280}button.red{background:#dc2626}a{color:#2563eb}"
    "table{width:100%;border-collapse:collapse;font-size:14px}td,th{padding:6px 4px;border-bottom:1px solid #eee;text-align:left}"
    "#drop{border:2px dashed #93c5fd;border-radius:10px;padding:18px;text-align:center;color:#2563eb;margin:8px 0}"
    "#drop.over{background:#eff6ff}small{color:#666}#msg{font-size:13px;min-height:18px}</style></head><body>"
    "<h1>ESP32-S3 文件管理 <small><a href=\"/\">← 首页</a> · <a href=\"/store\">商店</a></small></h1>"
    "<section><b>当前目录：</b><code id=\"cur\">/</code> "
    "<button class=\"gray\" onclick=\"go('/')\">/</button>"
    "<button class=\"gray\" onclick=\"go('/storage')\">/storage</button>"
    "<button class=\"gray\" onclick=\"go('/apps')\">/apps</button>"
    "<button onclick=\"updir()\">上一级</button> <button onclick=\"mk()\">新建目录</button></section>"
    "<section><b>上传（可拖拽多个文件到下面区域）</b>"
    "<div id=\"drop\">拖拽文件到这里，或点击选择文件<input type=\"file\" id=\"f\" multiple style=\"display:none\">"
    "<div><button onclick=\"document.getElementById('f').click()\">选择文件</button></div></div>"
    "<div id=\"msg\"></div></section>"
    "<section><table><thead><tr><th>名称</th><th>大小</th><th>操作</th></tr></thead><tbody id=\"tb\"></tbody></table></section>"
    "<script>"
    "let cur='/';"
    "function esc(s){return String(s==null?'':s).replace(/[&<>\"']/g,function(c){return {'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]})}"
    "function msg(s){document.getElementById('msg').textContent=s||''}"
    "function goPath(p){cur=p;document.getElementById('cur').textContent=p;load()}"
    "function go(p){goPath(p)}"
    "function updir(){if(cur==='/')return;let i=cur.lastIndexOf('/');goPath(i<=0?'/':cur.slice(0,i))}"
    "async function load(){let r=await fetch('/api/fs/list?path='+encodeURIComponent(cur));let j=await r.json();"
    "if(!j.ok){msg('加载失败: '+(j.error||''));return}"
    "let e=j.entries||[];document.getElementById('tb').innerHTML=e.length?e.map(function(x){"
    "let p=(cur==='/'?'':cur)+'/'+x.name;"
    "if(x.dir)return '<tr><td>📁 <a href=\"#\" onclick=\"go(\\''+esc(p)+'\\');return false\">'+esc(x.name)+'/</a></td><td>-</td><td><button class=red onclick=\"del(\\''+esc(p)+'\\')\">删除</button></td></tr>';"
    "let u='/api/fs/download?path='+encodeURIComponent(p);"
    "return '<tr><td>📄 '+esc(x.name)+'</td><td>'+x.size+'</td><td><a href=\"'+u+'\"><button>下载</button></a> <button class=red onclick=\"del(\\''+esc(p)+'\\')\">删除</button></td></tr>';"
    "}).join(''):'<tr><td colspan=3><small>空目录</small></td></tr>'}"
    "async function del(p){if(!confirm('删除 '+p+' ?'))return;let r=await fetch('/api/fs/remove?path='+encodeURIComponent(p),{method:'POST'});let j=await r.json();msg((j.ok?'已删除 ':'删除失败 ')+p);load()}"
    "async function mk(){let n=prompt('新目录名称');if(!n)return;let p=(cur==='/'?'':cur)+'/'+n;let r=await fetch('/api/fs/mkdir?path='+encodeURIComponent(p),{method:'POST'});let j=await r.json();msg(j.ok?'已创建 '+p:'失败: '+(j.msg||''));load()}"
    "async function up(files){for(const f of files){if(cur==='/'&&!confirm('当前是根目录，上传到 /storage ？'))return;"
    "let dir=cur==='/'?'/storage':cur;let p=dir+'/'+f.name;msg('上传 '+f.name+' ...');"
    "let r=await fetch('/api/fs/upload?path='+encodeURIComponent(p),{method:'POST',body:f});let j=await r.json();msg(j.ok?('已上传 '+p+' ('+j.bytes+' 字节)'):('上传失败 '+f.name+': '+(j.msg||'')))}"
    "goPath(cur==='/'?'/storage':cur)}"
    "document.getElementById('f').onchange=function(e){up(e.target.files)};"
    "let d=document.getElementById('drop');"
    "d.ondragover=function(e){e.preventDefault();d.classList.add('over')};d.ondragleave=function(){d.classList.remove('over')};"
    "d.ondrop=function(e){e.preventDefault();d.classList.remove('over');up(e.dataTransfer.files)};"
    "load();</script></body></html>";

static esp_err_t files_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, FILES_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t api_fs_list_get(httpd_req_t *req)
{
    char path[200];
    if (fs_query_path(req, "path", path, sizeof(path)) != 0 || !path[0]) {
        strcpy(path, "/");
    }
    if (!fs_path_ok(path)) {
        return send_json_result(req, false, "invalid path");
    }
    static char buf[8192];
    size_t off = 0;
    off += snprintf(buf + off, sizeof(buf) - off, "{\"ok\":true,\"path\":\"%s\",\"entries\":[", path);
    bool first = true;
    if (strcmp(path, "/") == 0) {
        off += snprintf(buf + off, sizeof(buf) - off,
                        "{\"name\":\"storage\",\"dir\":true,\"size\":0},{\"name\":\"apps\",\"dir\":true,\"size\":0}");
        first = false;
    } else {
        DIR *d = opendir(path);
        if (!d) {
            return send_json_result(req, false, "cannot open directory");
        }
        struct dirent *e;
        while ((e = readdir(d)) != NULL && off < sizeof(buf) - 260) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", strcmp(path, "/") == 0 ? "" : path, e->d_name);
            struct stat st;
            bool dir = (stat(full, &st) == 0 && S_ISDIR(st.st_mode));
            long size = (stat(full, &st) == 0 && !dir) ? (long)st.st_size : 0;
            char safe[80];
            size_t k = 0;
            for (size_t i = 0; e->d_name[i] && k < sizeof(safe) - 2; i++) {
                char ch = e->d_name[i];
                if (ch == '"' || ch == '\\') safe[k++] = '\\';
                safe[k++] = ch;
            }
            safe[k] = 0;
            off += snprintf(buf + off, sizeof(buf) - off, "%s{\"name\":\"%s\",\"dir\":%s,\"size\":%ld}",
                            first ? "" : ",", safe, dir ? "true" : "false", size);
            first = false;
        }
        closedir(d);
    }
    snprintf(buf + off, sizeof(buf) - off, "]}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t api_fs_download_get(httpd_req_t *req)
{
    char path[200];
    if (fs_query_path(req, "path", path, sizeof(path)) != 0 || !fs_path_ok(path) ||
        strcmp(path, "/") == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid path");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        return ESP_FAIL;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "open failed");
        return ESP_FAIL;
    }
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char disp[256];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%.180s\"", base);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    char buf[2048];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, (ssize_t)n) != ESP_OK) {
            fclose(f);
            httpd_resp_sendstr_chunk(req, NULL);
            return ESP_FAIL;
        }
    }
    fclose(f);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t api_fs_upload_post(httpd_req_t *req)
{
    char path[200];
    if (fs_query_path(req, "path", path, sizeof(path)) != 0 || !fs_path_ok(path) ||
        strcmp(path, "/") == 0 || strcmp(path, "/storage") == 0 || strcmp(path, "/apps") == 0) {
        return send_json_result(req, false, "invalid target path");
    }
    if (req->content_len <= 0 || req->content_len > 4 * 1024 * 1024) {
        return send_json_result(req, false, "bad content length (max 4MB)");
    }
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        return send_json_result(req, false, "target is a directory");
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        return send_json_result(req, false, "cannot create file");
    }
    char buf[2048];
    int remaining = req->content_len;
    while (remaining > 0) {
        int r = httpd_req_recv(req, buf, remaining > (int)sizeof(buf) ? (int)sizeof(buf) : remaining);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            fclose(f);
            unlink(path);
            return send_json_result(req, false, "recv failed");
        }
        if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) {
            fclose(f);
            unlink(path);
            return send_json_result(req, false, "write failed");
        }
        remaining -= r;
    }
    fclose(f);
    char msg[96];
    snprintf(msg, sizeof(msg), "uploaded %d bytes", req->content_len);
    return send_json_result(req, true, msg);
}

static esp_err_t api_fs_mkdir_post(httpd_req_t *req)
{
    char path[200];
    if (fs_query_path(req, "path", path, sizeof(path)) != 0 || !fs_path_ok(path) ||
        strcmp(path, "/") == 0 || strcmp(path, "/storage") == 0 || strcmp(path, "/apps") == 0) {
        return send_json_result(req, false, "invalid path");
    }
    if (mkdir(path, 0755) != 0) {
        return send_json_result(req, false, "mkdir failed");
    }
    return send_json_result(req, true, "directory created");
}

static esp_err_t api_fs_remove_post(httpd_req_t *req)
{
    char path[200];
    if (fs_query_path(req, "path", path, sizeof(path)) != 0 || !fs_path_ok(path) ||
        strcmp(path, "/") == 0 || strcmp(path, "/storage") == 0 || strcmp(path, "/apps") == 0) {
        return send_json_result(req, false, "invalid path");
    }
    int r = unlink(path);
    if (r != 0) r = rmdir(path);
    if (r != 0) {
        return send_json_result(req, false, errno == ENOTEMPTY ? "directory not empty" : "remove failed");
    }
    return send_json_result(req, true, "removed");
}

static esp_err_t web_svc_start(void)
{
    if (s_server) {
        return ESP_OK;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 16384;
    cfg.max_uri_handlers = 24;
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
        {.uri = "/files", .method = HTTP_GET, .handler = files_get},
        {.uri = "/api/fs/list", .method = HTTP_GET, .handler = api_fs_list_get},
        {.uri = "/api/fs/download", .method = HTTP_GET, .handler = api_fs_download_get},
        {.uri = "/api/fs/upload", .method = HTTP_POST, .handler = api_fs_upload_post},
        {.uri = "/api/fs/mkdir", .method = HTTP_POST, .handler = api_fs_mkdir_post},
        {.uri = "/api/fs/remove", .method = HTTP_POST, .handler = api_fs_remove_post},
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
