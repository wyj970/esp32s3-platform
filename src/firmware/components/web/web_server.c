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
extern void system_monitor_cpu(float *busy_pct, float *load);
#include "driver/gpio.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "soc/gpio_struct.h"

static const char *TAG = "web";

#define PLATFORM_VERSION "0.1.0"

static httpd_handle_t s_server;

static const char INDEX_HTML[] =
    "<!doctype html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ESP32-S3 Platform</title>"
    "<style>"
    "*{box-sizing:border-box}"
    "body{font-family:system-ui,-apple-system,'Segoe UI',sans-serif;max-width:860px;margin:24px auto;padding:0 16px;background:#f3f5f8;color:#1f2937;line-height:1.5}"
    ".hero{display:flex;align-items:center;justify-content:space-between;gap:12px;margin:0 0 18px;flex-wrap:wrap}"
    ".hero h1{font-size:24px;margin:0;letter-spacing:.2px}"
    ".hero .sub{font-size:13px;color:#6b7280;margin:2px 0 0}"
    ".ver{font-size:12px;color:#1d4ed8;background:#e8eefc;border-radius:999px;padding:3px 10px}"
    ".card{background:#fff;border-radius:12px;padding:16px 18px;box-shadow:0 1px 3px #00000014,0 4px 14px #00000008}"
    ".grid2{display:grid;grid-template-columns:1.05fr .95fr;gap:14px;align-items:start}"
    ".grid3{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:14px;align-items:stretch}"
    "h2{font-size:16px;margin:0 0 12px;display:flex;align-items:center;gap:8px}"
    ".hint{font-size:12px;color:#9ca3af;font-weight:400}"
    ".section-title{font-size:15px;margin:22px 0 10px;color:#374151}"
    "label{display:block;font-size:13px;color:#4b5563;margin:10px 0 4px}"
    "input{width:100%;padding:9px 10px;margin:0;border:1px solid #d1d5db;border-radius:8px;font-size:14px;outline:none;background:#fff}"
    "input:focus{border-color:#2563eb;box-shadow:0 0 0 3px #2563eb1f}"
    "button{padding:9px 18px;border:0;border-radius:8px;background:#2563eb;color:#fff;font-size:14px;cursor:pointer;margin-top:12px}"
    "button:hover{filter:brightness(.95)}"
    ".msg{font-size:13px;color:#2563eb;min-height:20px;margin-top:8px}"
    ".status table{width:100%;border-collapse:collapse;font-size:13px}"
    ".status td{padding:6px 0;border-bottom:1px solid #f0f2f5;vertical-align:top}"
    ".status tr:last-child td{border-bottom:0}"
    ".status td:first-child{color:#6b7280;width:96px;white-space:nowrap}"
    ".ok{color:#16a34a;font-weight:600}.bad{color:#dc2626;font-weight:600}"
    ".tool{display:flex;gap:12px;text-decoration:none;color:inherit;transition:transform .15s ease,box-shadow .15s ease;align-items:flex-start;min-width:0}"
    ".tool>div{min-width:0;flex:1}"
    "a.tool:hover{transform:translateY(-1px);box-shadow:0 4px 16px #00000018}"
    ".ico{flex:0 0 auto;width:44px;height:44px;border-radius:10px;display:flex;align-items:center;justify-content:center;font-size:11px;font-weight:700;letter-spacing:.4px;background:#e8eefc;color:#1d4ed8}"
    ".tool:nth-child(2) .ico{background:#dcfce7;color:#15803d}.tool:nth-child(3) .ico{background:#fef3c7;color:#b45309}"
    ".ssh .ico{background:#f3e8ff;color:#7e22ce}"
    ".tool h3{font-size:15px;margin:1px 0 5px}"
    ".tool p{font-size:12px;color:#6b7280;margin:0 0 8px;overflow-wrap:anywhere;word-break:break-word}"
    ".go{font-size:13px;color:#2563eb}"
    ".ssh code{display:block;width:100%;font-size:12px;background:#f3f4f6;border-radius:6px;padding:4px 8px;color:#111827;max-width:100%;overflow-wrap:anywhere;word-break:break-all;white-space:normal;line-height:1.5}"
    ".tip{font-size:12px;color:#6b7280;margin:8px 0 0}"
    ".tip code{background:#f3f4f6;border-radius:4px;padding:1px 5px;font-size:12px}"
    "@media(max-width:700px){body{margin:16px auto}.grid2,.grid3{grid-template-columns:1fr}.hero h1{font-size:21px}}"
    "</style></head><body>"
    "<div class=\"hero\"><div><h1>ESP32-S3 Platform</h1><div class=\"sub\">设备控制台 · 配网、状态与快捷入口</div></div>"
    "<span class=\"ver\">v" PLATFORM_VERSION "</span></div>"
    "<div class=\"grid2\">"
    "<section class=\"card\"><h2>WiFi 配网 <span class=\"hint\">连接并保存到设备</span></h2>"
    "<form onsubmit=\"return setWifi()\">"
    "<label for=\"ssid\">SSID</label><input id=\"ssid\" autocomplete=\"off\" placeholder=\"WiFi 名称\">"
    "<label for=\"pass\">密码</label><input id=\"pass\" type=\"password\" placeholder=\"留空表示开放网络\">"
    "<button type=\"submit\">连接并保存</button></form>"
    "<div id=\"wmsg\" class=\"msg\"></div></section>"
    "<section class=\"card\"><h2>设备状态</h2><div id=\"status\" class=\"status\">加载中...</div></section>"
    "</div>"
    "<h2 class=\"section-title\">快捷工具</h2>"
    "<div class=\"grid3\">"
    "<a class=\"card tool\" href=\"/store\"><span class=\"ico\">APP</span><div><h3>应用商店</h3>"
    "<p>安装、升级、卸载设备应用（WASM / 网页应用）</p><span class=\"go\">打开商店 →</span></div></a>"
    "<a class=\"card tool\" href=\"/files\"><span class=\"ico\">FILE</span><div><h3>文件管理</h3>"
    "<p>上传、下载、管理 /storage 与 /apps 中的文件</p><span class=\"go\">打开文件管理 →</span></div></a>"
    "<a class=\"card tool\" href=\"/hardware\"><span class=\"ico\">HW</span><div><h3>硬件信息</h3>"
    "<p>芯片信息、CPU/内存占用、引脚图与 GPIO 控制</p><span class=\"go\">查看硬件 →</span></div></a>"
    "<div class=\"card tool ssh\"><span class=\"ico\">SSH</span><div><h3>SSH 终端</h3>"
    "<p>端口 22 · 用户名任意</p><code id=\"sshcmd\">ssh admin@192.168.1.100</code>"
    "<div class=\"tip\">默认密码 <code>esp32s3</code>，请用 <code>passwd</code> 修改</div></div></div>"
    "</div>"
    "<script>"
    "function esc(s){return String(s==null?'':s).replace(/[&<>]/g,function(c){return {'&':'&amp;','<':'&lt;','>':'&gt;'}[c]})}"
    "async function refresh(){try{let r=await fetch('/api/status');let j=await r.json();"
    "let w=j.wifi;let cmd=document.getElementById('sshcmd');if(cmd)cmd.textContent='ssh admin@'+(w.ip||'192.168.1.100');"
    "document.getElementById('status').innerHTML='<table>'"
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
    "<style>"
    "*{box-sizing:border-box}"
    "body{font-family:system-ui,sans-serif;max-width:780px;margin:20px auto;padding:0 14px;background:#f5f6f8;color:#222}"
    "h1{font-size:22px;margin:0 0 14px;display:flex;align-items:baseline;justify-content:space-between;gap:10px;flex-wrap:wrap}"
    "h1 small{font-size:12px;font-weight:400;color:#2563eb}"
    ".toolbar{display:flex;align-items:center;justify-content:space-between;gap:10px;flex-wrap:wrap;margin-bottom:10px}"
    ".stats{display:flex;gap:6px;flex-wrap:wrap;font-size:12px}"
    ".pill{background:#e8eefc;color:#1d4ed8;border-radius:999px;padding:3px 10px}"
    ".pill.warn{background:#fef3c7;color:#92400e}"
    ".pill.muted{background:#e5e7eb;color:#4b5563}"
    ".tabs{display:flex;gap:6px;flex-wrap:wrap;margin:8px 0 12px}"
    ".tabs button{background:#e5e7eb;color:#374151;padding:6px 12px;border-radius:999px;font-size:13px}"
    ".tabs button.active{background:#2563eb;color:#fff}"
    ".card{background:#fff;border-radius:10px;padding:12px 14px;margin:10px 0;box-shadow:0 1px 3px #0002}"
    ".row{display:flex;justify-content:space-between;align-items:center;gap:10px;flex-wrap:wrap}"
    ".title{display:flex;align-items:center;gap:8px;flex-wrap:wrap}"
    ".name{font-weight:600}"
    ".ver{color:#6b7280;font-size:12px}"
    ".desc{margin:8px 0 6px;line-height:1.45}"
    ".meta{font-size:12px;color:#666;line-height:1.5}"
    ".badge{display:inline-block;font-size:11px;line-height:1.6;padding:1px 8px;border-radius:999px;background:#e5e7eb;color:#374151}"
    ".badge.ok{background:#dcfce7;color:#166534}"
    ".badge.off{background:#f3f4f6;color:#6b7280}"
    ".badge.warn{background:#fef3c7;color:#92400e}"
    ".badge.info{background:#dbeafe;color:#1e40af}"
    "button{padding:6px 14px;border:0;border-radius:6px;background:#2563eb;color:#fff;cursor:pointer;font-size:13px}"
    "button:hover{filter:brightness(.95)}"
    "button.del{background:#dc2626}button.gray{background:#6b7280}button.up{background:#d97706}"
    "small{color:#666}"
    "a{color:#2563eb;text-decoration:none}#msg{font-size:13px;color:#2563eb;min-height:20px;margin:4px 0}"
    ".empty{background:#fff;border-radius:10px;padding:18px;color:#666;text-align:center}"
    "</style></head><body>"
    "<h1>ESP32-S3 应用商店 <small><a href=\"/\">← 设备首页</a></small></h1>"
    "<div class=\"toolbar\">"
    "<button class=\"gray\" onclick=\"upd()\">刷新仓库索引 (pkg update)</button>"
    "<div id=\"stats\" class=\"stats\"></div>"
    "</div>"
    "<div id=\"msg\"></div>"
    "<div id=\"tabs\" class=\"tabs\"></div>"
    "<div id=\"list\">加载中...</div>"
    "<script>"
    "var APPS=[],CUR='all';"
    "function esc(s){return String(s==null?'':s).replace(/[&<>\"']/g,function(c){return {'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]})}"
    "function post(u){return fetch(u,{method:'POST'}).then(r=>r.json())}"
    "function tabHtml(id,label,n){return '<button class=\"'+(CUR===id?'active':'')+'\" onclick=\"setTab(\\''+id+'\\')\">'+label+' <span>'+n+'</span></button>'}"
    "function render(){"
    "let inst=APPS.filter(a=>a.installed);"
    "let upd=APPS.filter(a=>a.installed&&a.in_repo&&a.installed!==a.version);"
    "let nit=APPS.filter(a=>!a.installed);"
    "document.getElementById('stats').innerHTML="
    "'<span class=\"pill\">已安装 '+inst.length+'</span>'"
    "+'<span class=\"pill '+(upd.length?'warn':'muted')+'\">可更新 '+upd.length+'</span>'"
    "+'<span class=\"pill muted\">未安装 '+nit.length+'</span>';"
    "document.getElementById('tabs').innerHTML="
    "tabHtml('all','全部',APPS.length)+tabHtml('installed','已安装',inst.length)"
    "+tabHtml('updatable','可更新',upd.length)+tabHtml('uninstalled','未安装',nit.length);"
    "let list=APPS;"
    "if(CUR==='installed')list=inst;"
    "else if(CUR==='updatable')list=upd;"
    "else if(CUR==='uninstalled')list=nit;"
    "document.getElementById('list').innerHTML=list.length?list.map(function(x){"
    "let b='';"
    "if(!x.installed){b='<button onclick=\"inst(\\''+esc(x.name)+'\\')\">安装</button>';}"
    "else{"
    "if(x.in_repo&&x.version&&x.installed!==x.version){b+='<button class=\"up\" onclick=\"inst(\\''+esc(x.name)+'\\')\">升级到 v'+esc(x.version)+'</button> ';}"
    "b+='<button class=\"del\" onclick=\"rem(\\''+esc(x.name)+'\\')\">卸载</button>';"
    "}"
    "let badge='';"
    "if(x.installed&&x.in_repo&&x.version&&x.installed!==x.version){badge='<span class=\"badge warn\">可升级 v'+esc(x.installed)+' → v'+esc(x.version)+'</span>';}"
    "else if(x.installed){badge='<span class=\"badge ok\">已安装</span>';}"
    "else{badge='<span class=\"badge off\">未安装</span>';}"
    "if(x.installed&&x.autostart)badge+='<span class=\"badge info\">自启</span>';"
    "if(x.installed&&!x.in_repo)badge+='<span class=\"badge\">本地应用</span>';"
    "let meta=[];"
    "if(x.author)meta.push('作者: '+esc(x.author));"
    "if(x.permissions)meta.push('权限: '+esc(x.permissions));"
    "if(x.installed)meta.push('已装: v'+esc(x.installed));"
    "return '<div class=\"card\"><div class=\"row\"><div class=\"title\"><span class=\"name\">'+esc(x.name)+'</span>'"
    "+'<span class=\"ver\">v'+esc(x.version||x.installed||'-')+'</span>'+badge+'</div><div class=\"title\">'+b+'</div></div>'"
    "+'<div class=\"desc\">'+esc(x.description||'')+'</div>'"
    "+'<div class=\"meta\">'+meta.join(' · ')+'</div></div>';"
    "}).join(''):'<div class=\"empty\">'+(CUR==='uninstalled'?'没有未安装的应用':(APPS.length?'没有符合条件的应用':'仓库为空或尚未更新索引'))+'</div>';"
    "}"
    "async function load(){"
    "try{"
    "let r=await fetch('/api/store');let j=await r.json();"
    "let pkgs=j.packages||[],inst=j.installed||[];"
    "let imap={};inst.forEach(function(x){imap[x.name]=x});"
    "let map={};"
    "pkgs.forEach(function(x){map[x.name]={name:x.name,version:x.version,description:x.description,author:x.author,permissions:x.permissions||'',in_repo:true,installed:(imap[x.name]?imap[x.name].version:null),autostart:!!(imap[x.name]&&imap[x.name].autostart)};});"
    "inst.forEach(function(x){if(map[x.name]){map[x.name].installed=x.version;map[x.name].autostart=!!x.autostart;return;}"
    "map[x.name]={name:x.name,version:'',description:x.description||'',author:'',permissions:'',in_repo:false,installed:x.version,autostart:!!x.autostart};});"
    "APPS=Object.keys(map).map(function(k){return map[k]});"
    "APPS.sort(function(a,b){return (b.installed?1:0)-(a.installed?1:0)||a.name.localeCompare(b.name)});"
    "render();"
    "}catch(e){document.getElementById('list').innerHTML='<div class=\"empty\">加载失败: '+esc(e)+'</div>'}"
    "}"
    "function setTab(id){CUR=id;render()}"
    "async function upd(){document.getElementById('msg').textContent='更新中...';try{let r=await post('/api/pkg/update');document.getElementById('msg').textContent=r.msg||'';}catch(e){document.getElementById('msg').textContent='更新失败';}load()}"
    "async function inst(n){document.getElementById('msg').textContent='安装 '+n+' 中...';try{let r=await post('/api/pkg/install?name='+encodeURIComponent(n));document.getElementById('msg').textContent=r.msg||'';}catch(e){document.getElementById('msg').textContent='安装失败';}load()}"
    "async function rem(n){if(!confirm('卸载 '+n+' ?'))return;document.getElementById('msg').textContent='卸载中...';try{let r=await post('/api/pkg/remove?name='+encodeURIComponent(n));document.getElementById('msg').textContent=r.msg||'';}catch(e){document.getElementById('msg').textContent='卸载失败';}load()}"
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

static const char HARDWARE_HTML[] =
    "<!doctype html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ESP32-S3 硬件信息</title>"
    "<style>"
    "*{box-sizing:border-box}"
    "body{font-family:system-ui,-apple-system,'Segoe UI',sans-serif;max-width:1000px;margin:22px auto;padding:0 16px;background:#f3f5f8;color:#1f2937;line-height:1.5}"
    ".hero{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:16px;flex-wrap:wrap}"
    ".hero h1{font-size:23px;margin:0}.hero .sub{font-size:13px;color:#6b7280;margin-top:2px}"
    ".hero a{color:#2563eb;text-decoration:none;font-size:13px}"
    ".card{background:#fff;border-radius:12px;padding:16px 18px;box-shadow:0 1px 3px #00000014,0 4px 14px #00000008;margin-bottom:14px}"
    "h2{font-size:16px;margin:0 0 12px;display:flex;align-items:center;gap:8px}.hint{font-size:12px;font-weight:400;color:#9ca3af}"
    ".grid2{display:grid;grid-template-columns:1.15fr .85fr;gap:14px;align-items:stretch;margin-bottom:14px}.grid2 .card{margin-bottom:0}"
    ".kv{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:0 22px}"
    ".kv-item{display:flex;align-items:baseline;justify-content:space-between;gap:10px;padding:6px 0;border-bottom:1px solid #f0f2f5;font-size:13px;min-width:0}"
    ".kv-item span{color:#6b7280;white-space:nowrap}.kv-item b{font-weight:500;text-align:right;overflow-wrap:anywhere;word-break:break-word;min-width:0}"
    ".resource{margin-bottom:13px}.resource:last-child{margin-bottom:0}"
    ".res-head{display:flex;justify-content:space-between;gap:8px;font-size:13px;margin-bottom:5px}"
    ".res-sub{font-size:12px;color:#6b7280;line-height:1.45;overflow-wrap:anywhere}"
    ".bar{height:9px;background:#e5e7eb;border-radius:999px;overflow:hidden;margin-bottom:4px}"
    ".bar i{display:block;height:100%;width:0;border-radius:999px;background:#2563eb;transition:width .25s ease}"
    ".bar.cpu i{background:#f97316}.bar.psram i{background:#8b5cf6}"
    ".legend{display:flex;gap:10px 14px;flex-wrap:wrap;font-size:12px;color:#4b5563;margin:0 0 12px}"
    ".legend span{display:flex;align-items:center;gap:5px}"
    ".dot{width:10px;height:10px;border-radius:3px;display:inline-block}"
    ".dot.out{background:#22c55e}.dot.in{background:#3b82f6}.dot.gen{background:#8b5cf6}.dot.rsv{background:#cbd5e1}.dot.pwr{background:#ef4444}.dot.uart{background:#14b8a6}"
    ".pinout{overflow-x:auto;padding-bottom:4px}"
    ".board{display:grid;grid-template-columns:minmax(0,1fr) 128px minmax(0,1fr);gap:14px;align-items:stretch;min-width:780px}"
    ".side-title{font-size:11px;color:#6b7280;font-weight:600;margin:0 0 6px;text-align:center;letter-spacing:.2px}"
    ".pins{display:flex;flex-direction:column;gap:5px}"
    ".core{background:linear-gradient(180deg,#1e293b,#0f172a);color:#e2e8f0;border-radius:16px;padding:14px 8px;text-align:center;box-shadow:0 10px 22px #0f172a30;display:flex;flex-direction:column;align-items:center;gap:8px;position:relative;overflow:hidden}"
    ".core .usb{width:34px;height:9px;border-radius:2px;background:#64748b;margin-bottom:10px}"
    ".core .chip{font-size:15px;font-weight:700;letter-spacing:.5px;margin-top:38%}"
    ".core .boardname{font-size:10px;color:#93c5fd;line-height:1.3}"
    ".core .core-sub{font-size:9px;color:#94a3b8;line-height:1.5}"
    ".core .ant{position:absolute;top:26px;width:56px;height:34px;border:1px dashed #475569;border-radius:3px;background:repeating-linear-gradient(90deg,#334155 0 3px,transparent 3px 7px)}"
    ".pinrow{display:grid;grid-template-columns:20px minmax(0,1fr) auto;gap:6px;align-items:center;background:#fff;border:1px solid #e5e7eb;border-left:4px solid #cbd5e1;border-radius:8px;padding:5px 7px;min-height:45px}"
    ".pinrow.output{border-left-color:#22c55e}.pinrow.input{border-left-color:#3b82f6}.pinrow.generic{border-left-color:#8b5cf6}"
    ".pinrow.reserved{background:#f9fafb;color:#6b7280}.pinrow.power{border-left-color:#ef4444;background:#fff7f7}"
    ".pinrow.gnd{border-left-color:#475569;background:#f8fafc}.pinrow.control{border-left-color:#f59e0b;background:#fffbeb}.pinrow.uart{border-left-color:#14b8a6;background:#f0fdfa}"
    ".pnum{font-size:9px;color:#9ca3af;text-align:center;font-family:ui-monospace,Consolas,monospace}"
    ".ptop{display:flex;align-items:baseline;gap:5px;flex-wrap:wrap;min-width:0}"
    ".plabel{font-family:ui-monospace,Consolas,monospace;font-weight:700;font-size:12px;color:#111827;white-space:nowrap}"
    ".pinrow.reserved .plabel,.pinrow.gnd .plabel{color:#6b7280}"
    ".pname{font-size:11px;font-weight:600;color:#374151;white-space:nowrap}"
    ".pdesc{font-size:10px;color:#6b7280;line-height:1.35;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;margin-top:1px}"
    ".badge{font-size:9px;border-radius:999px;padding:0 5px;background:#f3f4f6;color:#6b7280;white-space:nowrap;line-height:1.6}"
    ".pact{display:flex;align-items:center;justify-content:flex-end;gap:3px;flex-wrap:wrap}"
    ".level{font-size:10px;border-radius:999px;padding:1px 5px;background:#f3f4f6;color:#374151;white-space:nowrap}"
    ".level.hi{background:#dcfce7;color:#166534}.level.lo{background:#e5e7eb;color:#374151}"
    "button{border:0;border-radius:6px;cursor:pointer;font-size:12px;padding:5px 9px;background:#2563eb;color:#fff}"
    "button:hover{filter:brightness(.95)}"
    "button.mini{padding:2px 6px;font-size:10px;border-radius:4px}button.gray{background:#6b7280}button.mini.lo{background:#64748b}button.mini.hi{background:#16a34a}"
    ".msg{position:fixed;left:50%;bottom:18px;transform:translateX(-50%);background:#111827;color:#fff;padding:8px 16px;border-radius:999px;font-size:13px;box-shadow:0 8px 24px #0003;z-index:99;max-width:90vw;text-align:center}"
    ".msg:empty{display:none}"
    ".tip{font-size:12px;color:#6b7280;margin:10px 0 0;line-height:1.55}"
    "@media(max-width:780px){.grid2{grid-template-columns:1fr}.kv{grid-template-columns:1fr}}"
    "</style></head><body>"
    "<div class=\"hero\"><div><h1>硬件信息与引脚</h1><div class=\"sub\">ESP32-S3 · bread-compact-wifi · 实际排针顺序与 GPIO 控制</div></div>"
    "<a href=\"/\">← 返回首页</a></div>"
    "<div class=\"grid2\">"
    "<section class=\"card\"><h2>硬件信息</h2><div id=\"hwtb\" class=\"kv\"><div>加载中...</div></div></section>"
    "<section class=\"card\"><h2>资源占用</h2>"
    "<div class=\"resource\"><div class=\"res-head\"><b>CPU 占用率</b><span id=\"cputxt\">--</span></div>"
    "<div class=\"bar cpu\"><i id=\"cpubar\"></i></div><div class=\"res-sub\" id=\"cpusub\">--</div></div>"
    "<div class=\"resource\"><div class=\"res-head\"><b>内部 SRAM</b><span id=\"inttxt\">--</span></div>"
    "<div class=\"bar\"><i id=\"intbar\"></i></div><div class=\"res-sub\" id=\"intsub\">--</div></div>"
    "<div class=\"resource\"><div class=\"res-head\"><b>PSRAM</b><span id=\"pstxt\">--</span></div>"
    "<div class=\"bar psram\"><i id=\"psbar\"></i></div><div class=\"res-sub\" id=\"pssub\">--</div></div>"
    "<div class=\"tip\" id=\"tasktip\"></div></section>"
    "</div>"
    "<section class=\"card\"><h2>引脚布局图 <span class=\"hint\">按开发板实际排针顺序：左侧从上到下、右侧从上到下</span></h2>"
    "<div class=\"legend\"><span><i class=\"dot out\"></i>可操作输出</span><span><i class=\"dot in\"></i>可读取输入</span>"
    "<span><i class=\"dot gen\"></i>通用可编程 GPIO</span><span><i class=\"dot rsv\"></i>占用/保留</span>"
    "<span><i class=\"dot pwr\"></i>电源/复位</span><span><i class=\"dot uart\"></i>UART0</span></div>"
    "<div class=\"pinout\"><div class=\"board\">"
    "<div><div class=\"side-title\">左侧排针（从上到下）</div><div class=\"pins\" id=\"pinleft\"></div></div>"
    "<div class=\"core\"><div class=\"usb\"></div><div class=\"ant\"></div><div class=\"chip\">ESP32-S3</div>"
    "<div class=\"boardname\">bread-compact-wifi</div><div class=\"core-sub\">16MB Flash<br>8MB Octal PSRAM<br>2.4GHz Wi-Fi + BLE</div></div>"
    "<div><div class=\"side-title\">右侧排针（从上到下）</div><div class=\"pins\" id=\"pinright\"></div></div>"
    "</div></div>"
    "<div class=\"tip\">说明：GPIO26–34 为内部 Flash/Octal PSRAM 占用（未引出排针），GPIO35–37 虽引出但被 Octal PSRAM 占用；GPIO3/45/46 为启动配置引脚，GPIO43/44 为 UART0，GPIO19/20 为 USB，GPIO4–7/15/16 为音频占用，GPIO41/42 为 I2C 总线。绿色/蓝色/紫色为可操作引脚，可点击低/高设置输出电平，电平每 3 秒自动刷新。</div>"
    "<div id=\"msg\" class=\"msg\"></div></section>"
    "<script>"
    "function esc(s){return String(s==null?'':s).replace(/[&<>\"']/g,function(c){return {'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]})}"
    "function fmt(b){if(b==null)return '-';if(b>=1048576)return (b/1048576).toFixed(1)+' MB';if(b>=1024)return (b/1024).toFixed(1)+' KB';return b+' B'}"
    "function pct(u,t){return t?Math.max(0,Math.min(100,u*100/t)):0}"
    "function kv(k,v){return '<div class=\"kv-item\"><span>'+k+'</span><b>'+v+'</b></div>'}"
    "let rendered=false;"
    "function badge(p){if(p.kind==='output')return '<span class=\"badge\">输出</span>';if(p.kind==='input')return '<span class=\"badge\">输入</span>';if(p.kind==='generic')return '<span class=\"badge\">通用</span>';if(p.kind==='power')return '<span class=\"badge\">电源</span>';if(p.kind==='gnd')return '<span class=\"badge\">地</span>';if(p.kind==='control')return '<span class=\"badge\">复位</span>';if(p.kind==='uart')return '<span class=\"badge\">串口</span>';return '<span class=\"badge\">占用</span>'}"
    "function pinHtml(p){"
    "let acts='';"
    "if(p.kind==='output')acts='<button class=\"mini lo\" onclick=\"setPin('+p.gpio+',0)\">低</button><button class=\"mini hi\" onclick=\"setPin('+p.gpio+',1)\">高</button>';"
    "else if(p.kind==='input')acts='';"
    "else if(p.kind==='generic')acts='<button class=\"mini lo\" onclick=\"setPin('+p.gpio+',0)\">低</button><button class=\"mini hi\" onclick=\"setPin('+p.gpio+',1)\">高</button>';"
    "let lv=p.operable?'<span class=\"level\" id=\"lv-'+p.gpio+'\">'+(p.level?'高 (1)':'低 (0)')+'</span>':'';"
    "return '<div class=\"pinrow '+p.kind+'\"><div class=\"pnum\">'+p.pos+'</div><div class=\"pmain\"><div class=\"ptop\"><span class=\"plabel\">'+esc(p.gpio)+'</span><span class=\"pname\">'+esc(p.name)+'</span>'+badge(p)+'</div>'"
    "+'<div class=\"pdesc\" title=\"'+esc(p.desc)+'\">'+esc(p.desc)+'</div></div><div class=\"pact\">'+lv+acts+'</div></div>';"
    "}"
    "function renderPins(pins){"
    "if(rendered)return;rendered=true;"
    "let l=pins.filter(function(p){return p.side==='left'}).sort(function(a,b){return a.pos-b.pos});"
    "let r=pins.filter(function(p){return p.side==='right'}).sort(function(a,b){return a.pos-b.pos});"
    "document.getElementById('pinleft').innerHTML=l.map(pinHtml).join('');"
    "document.getElementById('pinright').innerHTML=r.map(pinHtml).join('');"
    "}"
    "function renderHw(j){"
    "let hw='';"
    "hw+=kv('芯片型号',esc(j.chip))+kv('芯片版本','rev v'+esc(j.revision));"
    "hw+=kv('核心数',esc(j.cores)+' 核')+kv('主频','240 MHz');"
    "hw+=kv('Flash',fmt(j.flash_bytes))+kv('PSRAM',fmt(j.mem?j.mem.psram_total:0));"
    "hw+=kv('无线功能',(j.wifi?'Wi-Fi':'')+(j.ble&&j.wifi?' + ':'')+(j.ble?'BLE':''))+kv('板型',esc(j.board));"
    "hw+=kv('MAC 地址','<code>'+esc(j.mac)+'</code>')+kv('IP 地址',esc(j.ip||'-'));"
    "hw+=kv('主机名',esc(j.hostname))+kv('固件版本','v'+esc(j.firmware));"
    "hw+=kv('ESP-IDF',esc(j.idf))+kv('运行时间',esc(j.uptime)+' 秒');"
    "hw+=kv('FreeRTOS 任务',esc(j.tasks)+' 个');"
    "document.getElementById('hwtb').innerHTML=hw;"
    "let cpu=Math.max(0,Math.min(100,j.cpu_pct||0));"
    "document.getElementById('cputxt').textContent=cpu.toFixed(1)+'%';"
    "document.getElementById('cpubar').style.width=cpu+'%';"
    "document.getElementById('cpusub').textContent='负载近似: '+(j.load||0).toFixed(2);"
    "let m=j.mem||{};let iu=pct(m.internal_used,m.internal_total),pu=pct(m.psram_used,m.psram_total);"
    "document.getElementById('inttxt').textContent=iu.toFixed(1)+'%';document.getElementById('intbar').style.width=iu+'%';"
    "document.getElementById('intsub').textContent='已用 '+fmt(m.internal_used)+' / '+fmt(m.internal_total)+'，最大空闲块 '+fmt(m.internal_largest);"
    "document.getElementById('pstxt').textContent=(m.psram_total?pu.toFixed(1)+'%':'无');document.getElementById('psbar').style.width=pu+'%';"
    "document.getElementById('pssub').textContent=m.psram_total?('已用 '+fmt(m.psram_used)+' / '+fmt(m.psram_total)):'未检测到 PSRAM';"
    "document.getElementById('tasktip').textContent='资源每 3 秒刷新，引脚电平变化实时推送';"
    "}"
    "async function load(){try{let r=await fetch('/api/hw');let j=await r.json();renderHw(j);renderPins(j.pins||[]);"
    "(j.pins||[]).forEach(function(p){let e=document.getElementById('lv-'+p.gpio);if(e){e.textContent=p.level?'高 (1)':'低 (0)';e.className='level '+(p.level?'hi':'lo')}});"
    "}catch(e){document.getElementById('msg').textContent='获取硬件信息失败: '+e}}"
    "function toast(s){let m=document.getElementById('msg');m.textContent=s;clearTimeout(window._mt);window._mt=setTimeout(function(){m.textContent=''},3200);}"
    "async function setPin(pin,level){try{let r=await fetch('/api/gpio?pin='+pin+'&level='+level,{method:'POST'});let j=await r.json();"
    "toast(j.ok?('GPIO'+pin+' 已设为'+(level?'高电平 (1)':'低电平 (0)')):('操作失败: '+(j.msg||'')));load();"
    "}catch(e){toast('操作失败: '+e)}}"
    "async function readPin(pin){try{let r=await fetch('/api/gpio?pin='+pin+'&mode=in',{method:'POST'});let j=await r.json();"
    "if(j.ok){let e=document.getElementById('lv-'+pin);if(e){e.textContent=j.level?'高 (1)':'低 (0)';e.className='level '+(j.level?'hi':'lo')}"
    "toast('GPIO'+pin+' 当前电平: '+(j.level?'高 (1)':'低 (0)'));}else toast('读取失败: '+(j.msg||''));"
    "}catch(e){toast('读取失败: '+e)}}"
    "function applyLevels(levels){Object.keys(levels||{}).forEach(function(pin){let e=document.getElementById('lv-'+pin);if(e){let v=levels[pin]?1:0;e.textContent=v?'高 (1)':'低 (0)';e.className='level '+(v?'hi':'lo')}})}"
    "let ws=null;"
    "function connectWs(){try{let proto=location.protocol==='https:'?'wss://':'ws://';ws=new WebSocket(proto+location.host+'/ws/gpio');ws.onopen=function(){try{ws.send('hello')}catch(e){}};ws.onmessage=function(ev){try{let m=JSON.parse(ev.data);if(m&&m.levels)applyLevels(m.levels)}catch(e){}};ws.onclose=function(){setTimeout(connectWs,1500)};ws.onerror=function(){try{ws.close()}catch(e){}}}catch(e){setTimeout(connectWs,1500)}}"
    "connectWs();"
    "load();setInterval(load,3000);"
    "</script></body></html>";

typedef struct {
    int pos;
    const char *side;
    const char *gpio;
    int num;
    const char *name;
    const char *desc;
    const char *kind;
} hw_pin_t;

static const hw_pin_t s_hw_pins[] = {
    {1, "left", "3V3", -1, "电源", "3.3V 电源输出", "power"},
    {2, "left", "3V3", -1, "电源", "3.3V 电源输出", "power"},
    {3, "left", "RST", -1, "EN/复位", "芯片复位（低有效）", "control"},
    {4, "left", "4", -1, "MIC_WS", "I2S 麦克风 WS 时钟（占用）", "reserved"},
    {5, "left", "5", -1, "MIC_SCK", "I2S 麦克风 SCK 时钟（占用）", "reserved"},
    {6, "left", "6", -1, "MIC_DIN", "I2S 麦克风数据输入（占用）", "reserved"},
    {7, "left", "7", -1, "SPK_DOUT", "I2S 扬声器数据输出（占用）", "reserved"},
    {8, "left", "15", -1, "SPK_BCLK", "I2S 扬声器位时钟（占用）", "reserved"},
    {9, "left", "16", -1, "SPK_LRCK", "I2S 扬声器左右声道时钟（占用）", "reserved"},
    {10, "left", "17", 17, "GPIO17", "通用可编程 GPIO", "generic"},
    {11, "left", "18", 18, "LAMP", "板载灯/功放控制（可输出）", "output"},
    {12, "left", "8", 8, "GPIO8", "通用可编程 GPIO", "generic"},
    {13, "left", "3", -1, "JTAG/STRAP", "JTAG/启动配置引脚（保留）", "reserved"},
    {14, "left", "46", -1, "STRAP", "启动配置引脚（保留）", "reserved"},
    {15, "left", "9", 9, "GPIO9", "通用可编程 GPIO", "generic"},
    {16, "left", "10", 10, "GPIO10", "通用可编程 GPIO", "generic"},
    {17, "left", "11", 11, "GPIO11", "通用可编程 GPIO", "generic"},
    {18, "left", "12", 12, "GPIO12", "通用可编程 GPIO", "generic"},
    {19, "left", "13", 13, "GPIO13", "通用可编程 GPIO", "generic"},
    {20, "left", "14", 14, "GPIO14", "通用可编程 GPIO", "generic"},
    {21, "left", "5V", -1, "电源", "5V 电源（输入/输出）", "power"},
    {22, "left", "GND", -1, "地", "电源地", "gnd"},
    {1, "right", "GND", -1, "地", "电源地", "gnd"},
    {2, "right", "TX", -1, "UART0 TX", "GPIO43 / 串口发送（保留）", "uart"},
    {3, "right", "RX", -1, "UART0 RX", "GPIO44 / 串口接收（保留）", "uart"},
    {4, "right", "1", 1, "GPIO1", "通用可编程 GPIO", "generic"},
    {5, "right", "2", 2, "GPIO2", "通用可编程 GPIO", "generic"},
    {6, "right", "42", -1, "I2C_SCL", "I2C 总线 SCL（OLED 0x3C，占用）", "reserved"},
    {7, "right", "41", -1, "I2C_SDA", "I2C 总线 SDA（OLED 0x3C，占用）", "reserved"},
    {8, "right", "40", 40, "VOL+", "音量增大按键", "input"},
    {9, "right", "39", 39, "VOL-", "音量减小按键", "input"},
    {10, "right", "38", 38, "GPIO38", "通用可编程 GPIO", "generic"},
    {11, "right", "37", -1, "PSRAM", "Octal PSRAM 占用（GPIO37）", "reserved"},
    {12, "right", "36", -1, "PSRAM", "Octal PSRAM 占用（GPIO36）", "reserved"},
    {13, "right", "35", -1, "PSRAM", "Octal PSRAM 占用（GPIO35）", "reserved"},
    {14, "right", "0", 0, "BOOT", "BOOT 按键（按下为低，启动/下载模式）", "input"},
    {15, "right", "45", -1, "STRAP", "启动配置引脚（保留）", "reserved"},
    {16, "right", "48", 48, "LED", "板载状态 LED（可输出）", "output"},
    {17, "right", "47", 47, "TOUCH", "触摸按键", "input"},
    {18, "right", "21", 21, "GPIO21", "通用可编程 GPIO", "generic"},
    {19, "right", "20", -1, "USB_D+", "USB-Serial/JTAG D+（USB 口占用）", "reserved"},
    {20, "right", "19", -1, "USB_D-", "USB-Serial/JTAG D-（USB 口占用）", "reserved"},
    {21, "right", "GND", -1, "地", "电源地", "gnd"},
    {22, "right", "GND", -1, "地", "电源地", "gnd"},
};

/* 1 = output-capable, 2 = input-only, 3 = generic bidirectional */
static int hw_gpio_kind(int pin)
{
    if (pin == 18 || pin == 48) return 1;
    if (pin == 0 || pin == 39 || pin == 40 || pin == 47) return 2;
    if (pin == 1 || pin == 2 || pin == 8 || pin == 9 || pin == 10 || pin == 11 ||
        pin == 12 || pin == 13 || pin == 14 || pin == 17 || pin == 21 || pin == 38) return 3;
    return 0;
}
static bool s_gpio_out_state[49];
static bool s_gpio_prepared[49];

static void hw_prepare_generic_input(int pin)
{
    if (pin < 0 || pin > 48) return;
    gpio_set_direction((gpio_num_t)pin, GPIO_MODE_INPUT);
    gpio_set_pull_mode((gpio_num_t)pin, GPIO_PULLDOWN_ONLY);
}

static bool hw_pin_output_enabled(int pin)
{
    if (pin < 0 || pin > 48) return false;
    if (pin < 32) return ((GPIO.enable >> pin) & 1U) != 0;
    return (((GPIO.enable1.val >> (pin - 32)) & 1U) != 0);
}

/* Read output latch for output pins (works even for GPIO_MODE_OUTPUT-only pins),
 * otherwise read the input pad level. */
static int hw_read_pin_level(int pin)
{
    if (pin < 0 || pin > 48) return 0;
    if (hw_pin_output_enabled(pin)) {
        if (pin < 32) return (int)((GPIO.out >> pin) & 1U);
        return (int)((GPIO.out1.val >> (pin - 32)) & 1U);
    }
    return gpio_get_level((gpio_num_t)pin) ? 1 : 0;
}

static esp_err_t hardware_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, HARDWARE_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t api_hw_get(httpd_req_t *req)
{
    static char body[12288];
    size_t off = 0;
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    uint32_t flash_size = 0;
    if (esp_flash_get_size(NULL, &flash_size) != ESP_OK || flash_size == 0) {
        flash_size = 16u * 1024u * 1024u;
    }
    size_t it_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    size_t it_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t it_used = it_total > it_free ? it_total - it_free : 0;
    size_t it_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t ps_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    size_t ps_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t ps_used = ps_total > ps_free ? ps_total - ps_free : 0;
    float cpu = 0.0f, load = 0.0f;
    system_monitor_cpu(&cpu, &load);
    char ip[16] = "";
    netcfg_get_ip(ip, sizeof(ip));
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    int64_t uptime_s = esp_timer_get_time() / 1000000;
    bool wifi = (ci.features & CHIP_FEATURE_WIFI_BGN) != 0;
    bool ble = (ci.features & CHIP_FEATURE_BLE) != 0;
    int rev_major = ci.revision / 100;
    int rev_minor = ci.revision % 100;
    const char *idf = esp_get_idf_version();

    off += snprintf(body + off, sizeof(body) - off,
                    "{\"ok\":true,\"chip\":\"ESP32-S3\",\"revision\":\"%d.%d\",\"cores\":%d,"
                    "\"features\":%u,\"wifi\":%s,\"ble\":%s,\"board\":\"bread-compact-wifi\","
                    "\"firmware\":\"%s\",\"idf\":\"%s\",\"flash_bytes\":%u,"
                    "\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"ip\":\"%s\",\"hostname\":\"esp32s3\","
                    "\"uptime\":%lld,\"cpu_pct\":%.1f,\"load\":%.2f,\"tasks\":%u,"
                    "\"mem\":{\"internal_total\":%u,\"internal_free\":%u,\"internal_used\":%u,"
                    "\"internal_largest\":%u,\"psram_total\":%u,\"psram_free\":%u,\"psram_used\":%u},"
                    "\"pins\":[",
                    rev_major, rev_minor, (int)ci.cores, (unsigned)ci.features,
                    wifi ? "true" : "false", ble ? "true" : "false", PLATFORM_VERSION, idf,
                    (unsigned)flash_size, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], ip,
                    (long long)uptime_s, cpu, load, (unsigned)uxTaskGetNumberOfTasks(),
                    (unsigned)it_total, (unsigned)it_free, (unsigned)it_used, (unsigned)it_largest,
                    (unsigned)ps_total, (unsigned)ps_free, (unsigned)ps_used);
    for (size_t i = 0; i < sizeof(s_hw_pins) / sizeof(s_hw_pins[0]); i++) {
        const hw_pin_t *p = &s_hw_pins[i];
        bool operable = p->num >= 0;
        int level = 0;
        if (operable) {
            if (strcmp(p->kind, "generic") == 0 && p->num >= 0 && p->num <= 48 &&
                !s_gpio_prepared[p->num] && !hw_pin_output_enabled(p->num)) {
                hw_prepare_generic_input(p->num);
                s_gpio_prepared[p->num] = true;
            }
            level = hw_read_pin_level(p->num);
        }
        off += snprintf(body + off, sizeof(body) - off,
                        "%s{\"pos\":%d,\"gpio\":\"%s\",\"num\":%d,\"name\":\"%s\",\"desc\":\"%s\","
                        "\"kind\":\"%s\",\"side\":\"%s\",\"operable\":%s,\"level\":%d}",
                        i ? "," : "", p->pos, p->gpio, p->num, p->name, p->desc, p->kind, p->side,
                        operable ? "true" : "false", level);
        if (off >= sizeof(body) - 64) break;
    }
    snprintf(body + off, sizeof(body) - off, "]}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t api_gpio_post(httpd_req_t *req)
{
    char q[128], val[24];
    int pin = -1;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "pin", val, sizeof(val)) == ESP_OK) {
        pin = atoi(val);
    }
    int kind = hw_gpio_kind(pin);
    if (kind == 0) {
        return send_json_result(req, false, "pin not operable");
    }
    bool has_level = (httpd_query_key_value(q, "level", val, sizeof(val)) == ESP_OK);
    if (has_level) {
        if (kind == 2) {
            return send_json_result(req, false, "input pin is read-only");
        }
        int level = atoi(val) ? 1 : 0;
        gpio_set_direction((gpio_num_t)pin, GPIO_MODE_INPUT_OUTPUT);
        gpio_set_pull_mode((gpio_num_t)pin, GPIO_FLOATING);
        gpio_set_level((gpio_num_t)pin, level);
        s_gpio_out_state[pin] = true;
        s_gpio_prepared[pin] = true;
        char out[128];
        snprintf(out, sizeof(out), "{\"ok\":true,\"pin\":%d,\"mode\":\"out\",\"level\":%d}", pin,
                 hw_read_pin_level(pin));
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, out);
    }
    /* input/read: generic pins use pulldown to avoid floating/crosstalk; buttons use pullup */
    if (kind == 3) {
        hw_prepare_generic_input(pin);
        s_gpio_out_state[pin] = false;
        s_gpio_prepared[pin] = true;
    } else if (kind == 2) {
        gpio_set_direction((gpio_num_t)pin, GPIO_MODE_INPUT);
        gpio_set_pull_mode((gpio_num_t)pin, GPIO_PULLUP_ONLY);
    } else {
        if (!s_gpio_out_state[pin] && !s_gpio_prepared[pin]) hw_prepare_generic_input(pin);
    }
    int level = hw_read_pin_level(pin);
    char out[128];
    snprintf(out, sizeof(out), "{\"ok\":true,\"pin\":%d,\"mode\":\"in\",\"level\":%d}", pin, level);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}



#define WS_MAX_CLIENTS 4
static int s_ws_fds[WS_MAX_CLIENTS] = {-1, -1, -1, -1};
static SemaphoreHandle_t s_ws_lock;
static volatile bool s_ws_welcome;
static volatile int64_t s_ws_welcome_at;
static bool s_ws_task_started;

static void ws_client_add(int fd)
{
    if (!s_ws_lock) return;
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    bool added = false;
    for (int i = 0; i < WS_MAX_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) {
            added = false;
            goto done;
        }
    }
    for (int i = 0; i < WS_MAX_CLIENTS; i++) {
        if (s_ws_fds[i] == -1) {
            s_ws_fds[i] = fd;
            added = true;
            break;
        }
    }
done:
    if (added) {
        s_ws_welcome = true;
        s_ws_welcome_at = esp_timer_get_time();
    }
    xSemaphoreGive(s_ws_lock);
}

static void ws_client_remove(int fd)
{
    if (!s_ws_lock) return;
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    for (int i = 0; i < WS_MAX_CLIENTS; i++) {
        if (s_ws_fds[i] == fd) s_ws_fds[i] = -1;
    }
    xSemaphoreGive(s_ws_lock);
}

static esp_err_t ws_gpio_handler(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    if (req->method == HTTP_GET) {
        return ESP_OK;
    }
    httpd_ws_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    uint8_t buf[128];
    frame.payload = buf;
    if (httpd_ws_recv_frame(req, &frame, sizeof(buf)) == ESP_OK) {
        if (frame.type == HTTPD_WS_TYPE_CLOSE) {
            ws_client_remove(fd);
        } else if (frame.type == HTTPD_WS_TYPE_TEXT) {
            /* browser sends "hello" on open: register this socket for pushes */
            ws_client_add(fd);
        }
    }
    return ESP_OK;
}

static void ws_build_levels(char *buf, size_t cap)
{
    size_t off = (size_t)snprintf(buf, cap, "{\"type\":\"gpio\",\"levels\":{");
    bool first = true;
    for (size_t i = 0; i < sizeof(s_hw_pins) / sizeof(s_hw_pins[0]); i++) {
        const hw_pin_t *p = &s_hw_pins[i];
        if (p->num < 0) continue;
        int lv = hw_read_pin_level(p->num);
        off += (size_t)snprintf(buf + off, cap - off, "%s\"%d\":%d", first ? "" : ",", p->num, lv);
        first = false;
        if (off >= cap - 32) break;
    }
    snprintf(buf + off, cap - off, "}}");
}

static void ws_broadcast(const char *msg)
{
    if (!s_ws_lock) return;
    int fds[WS_MAX_CLIENTS];
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    memcpy(fds, s_ws_fds, sizeof(fds));
    xSemaphoreGive(s_ws_lock);
    httpd_ws_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.final = true;
    frame.type = HTTPD_WS_TYPE_TEXT;
    frame.payload = (uint8_t *)msg;
    frame.len = strlen(msg);
    for (int i = 0; i < WS_MAX_CLIENTS; i++) {
        if (fds[i] < 0) continue;
        esp_err_t werr = httpd_ws_send_frame_async(s_server, fds[i], &frame);
        if (werr != ESP_OK) {
            ESP_LOGW(TAG, "ws send fd=%d failed: %s", fds[i], esp_err_to_name(werr));
            ws_client_remove(fds[i]);
        }
    }
}

static void ws_gpio_task(void *arg)
{
    (void)arg;
    int last[sizeof(s_hw_pins) / sizeof(s_hw_pins[0])];
    bool last_valid = false;
    while (1) {
        bool changed = false;
        for (size_t i = 0; i < sizeof(s_hw_pins) / sizeof(s_hw_pins[0]); i++) {
            const hw_pin_t *p = &s_hw_pins[i];
            if (p->num < 0) {
                last[i] = 0;
                continue;
            }
            if (strcmp(p->kind, "generic") == 0 && p->num <= 48 && !s_gpio_prepared[p->num] &&
                !hw_pin_output_enabled(p->num)) {
                hw_prepare_generic_input(p->num);
                s_gpio_prepared[p->num] = true;
            }
            int lv = hw_read_pin_level(p->num);
            if (!last_valid || last[i] != lv) changed = true;
            last[i] = lv;
        }
        bool welcome = false;
        if (s_ws_welcome && (esp_timer_get_time() - s_ws_welcome_at) >= 120000) {
            s_ws_welcome = false;
            welcome = true;
        }
        if (changed || welcome) {
            char msg[512];
            ws_build_levels(msg, sizeof(msg));
            ws_broadcast(msg);
        }
        last_valid = true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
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
        {.uri = "/hardware", .method = HTTP_GET, .handler = hardware_get},
        {.uri = "/api/hw", .method = HTTP_GET, .handler = api_hw_get},
        {.uri = "/api/gpio", .method = HTTP_POST, .handler = api_gpio_post},
        {.uri = "/ws/gpio", .method = HTTP_GET, .handler = ws_gpio_handler, .is_websocket = true},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }
    if (!s_ws_lock) s_ws_lock = xSemaphoreCreateMutex();
    if (!s_ws_task_started) {
        s_ws_task_started = true;
        xTaskCreate(ws_gpio_task, "gpio_ws", 6144, NULL, 2, NULL);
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
