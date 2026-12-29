#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "svc.h"

static const char *TAG = "netcfg";

#define WIFI_NVS_NS "wifi"
#define SUPERVISOR_PERIOD_MS 500
#define MAX_CONNECT_TRIES 8
#define RETRY_INTERVAL_US (2 * 1000 * 1000)

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static volatile bool s_inited;
static volatile bool s_running;
static volatile bool s_connected;
static volatile bool s_ap_on;
static volatile bool s_ap_forced;
static volatile bool s_have_creds;
static volatile int s_retries;
static char s_sta_ssid[33];
static char s_sta_pass[65];
static char s_ip[16];
static char s_ap_ssid[33];
static int s_rssi;
static int64_t s_last_retry_us;
static TaskHandle_t s_task;

static const char *auth_str(wifi_auth_mode_t m)
{
    switch (m) {
    case WIFI_AUTH_OPEN: return "OPEN";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/3";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-ENT";
    default: return "?";
    }
}

static void make_ap_ssid(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "ESP32S3-%02X%02X", mac[4], mac[5]);
}

static void load_creds(void)
{
    nvs_handle_t h;
    s_have_creds = false;
    s_ap_forced = false;
    s_sta_ssid[0] = 0;
    s_sta_pass[0] = 0;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_sta_ssid);
        if (nvs_get_str(h, "ssid", s_sta_ssid, &len) == ESP_OK && s_sta_ssid[0] != 0) {
            s_have_creds = true;
        }
        len = sizeof(s_sta_pass);
        nvs_get_str(h, "pass", s_sta_pass, &len);
        uint8_t v = 0;
        if (nvs_get_u8(h, "ap_force", &v) == ESP_OK) {
            s_ap_forced = (v != 0);
        }
        nvs_close(h);
    }
}

static void save_creds(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass ? pass : "");
    nvs_commit(h);
    nvs_close(h);
}

static void save_ap_forced(bool on)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, "ap_force", on ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

static esp_err_t apply_ap(bool on)
{
    if (on) {
        wifi_config_t ap = {0};
        size_t n = strlen(s_ap_ssid);
        if (n > sizeof(ap.ap.ssid)) {
            n = sizeof(ap.ap.ssid);
        }
        memcpy(ap.ap.ssid, s_ap_ssid, n);
        ap.ap.ssid_len = (uint8_t)n;
        ap.ap.channel = 1;
        ap.ap.authmode = WIFI_AUTH_OPEN;
        ap.ap.max_connection = 4;
        esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &ap);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "set AP config failed: %s", esp_err_to_name(err));
            return err;
        }
        if (s_running) {
            err = esp_wifi_set_mode(WIFI_MODE_APSTA);
            if (err != ESP_OK) {
                return err;
            }
        }
        s_ap_on = true;
        ESP_LOGI(TAG, "AP started: SSID=%s http://192.168.4.1", s_ap_ssid);
    } else {
        s_ap_on = false;
        if (s_running) {
            esp_wifi_set_mode(WIFI_MODE_STA);
        }
        ESP_LOGI(TAG, "AP stopped");
    }
    return ESP_OK;
}

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_DISCONNECTED) {
            wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
            s_connected = false;
            s_ip[0] = 0;
            s_rssi = 0;
            s_retries++;
            ESP_LOGW(TAG, "STA disconnected (reason %d, retry %d)", e ? e->reason : -1, s_retries);
        } else if (id == WIFI_EVENT_STA_START) {
            ESP_LOGI(TAG, "STA started");
        }
    } else if (base == IP_EVENT) {
        if (id == IP_EVENT_STA_GOT_IP) {
            ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
            esp_ip4addr_ntoa(&e->ip_info.ip, s_ip, sizeof(s_ip));
            s_connected = true;
            s_retries = 0;
            wifi_ap_record_t rec;
            if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) {
                s_rssi = rec.rssi;
            }
            ESP_LOGI(TAG, "STA connected: ip=%s ssid=%s rssi=%d", s_ip, s_sta_ssid, s_rssi);
        } else if (id == IP_EVENT_STA_LOST_IP) {
            s_connected = false;
            s_ip[0] = 0;
        }
    }
}

static void supervisor_task(void *arg)
{
    (void)arg;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(SUPERVISOR_PERIOD_MS));
        if (!s_running) {
            continue;
        }
        int64_t now = esp_timer_get_time();
        if (s_have_creds && !s_connected) {
            if (now - s_last_retry_us >= RETRY_INTERVAL_US) {
                s_last_retry_us = now;
                esp_wifi_connect();
            }
            if (s_retries >= MAX_CONNECT_TRIES && !s_ap_on) {
                ESP_LOGW(TAG, "STA connect failed too many times, enabling provisioning AP");
                apply_ap(true);
            }
        } else if (s_connected && s_ap_on && !s_ap_forced) {
            apply_ap(false);
        }
    }
}

static esp_err_t wifi_svc_start(void)
{
    if (s_running) {
        return ESP_OK;
    }
    esp_err_t err;
    if (!s_inited) {
        esp_netif_init();
        err = esp_event_loop_create_default();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            return err;
        }
        s_sta_netif = esp_netif_create_default_wifi_sta();
        s_ap_netif = esp_netif_create_default_wifi_ap();
        esp_netif_set_hostname(s_sta_netif, "esp32s3");
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        err = esp_wifi_init(&cfg);
        if (err != ESP_OK) {
            return err;
        }
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL, NULL);
        esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL, NULL);
        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        s_inited = true;
    }
    load_creds();
    make_ap_ssid();
    s_connected = false;
    s_ip[0] = 0;
    s_retries = 0;
    s_last_retry_us = 0;

    err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) {
        return err;
    }
    if (s_have_creds) {
        wifi_config_t sta = {0};
        size_t sl = strlen(s_sta_ssid);
        if (sl > sizeof(sta.sta.ssid)) sl = sizeof(sta.sta.ssid);
        memcpy(sta.sta.ssid, s_sta_ssid, sl);
        size_t pl = strlen(s_sta_pass);
        if (pl > sizeof(sta.sta.password)) pl = sizeof(sta.sta.password) - 1;
        memcpy(sta.sta.password, s_sta_pass, pl);
        sta.sta.threshold.authmode = strlen(s_sta_pass) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        esp_wifi_set_config(WIFI_IF_STA, &sta);
    }
    esp_wifi_start();
    s_running = true;
    if (!s_task) {
        xTaskCreate(supervisor_task, "netcfg", 3072, NULL, 4, &s_task);
    }
    if (!s_have_creds || s_ap_forced) {
        apply_ap(true);
    } else {
        s_ap_on = false;
    }
    ESP_LOGI(TAG, "wifi service started (creds=%s, ap_forced=%s)", s_have_creds ? "yes" : "no",
             s_ap_forced ? "yes" : "no");
    return ESP_OK;
}

static esp_err_t wifi_svc_stop(void)
{
    if (!s_running) {
        return ESP_OK;
    }
    s_running = false;
    s_connected = false;
    s_ap_on = false;
    s_ip[0] = 0;
    esp_wifi_stop();
    ESP_LOGI(TAG, "wifi service stopped");
    return ESP_OK;
}

static bool wifi_svc_running(void)
{
    return s_running;
}

esp_err_t netcfg_init(void)
{
    static const svc_desc_t d = {
        .name = "wifi",
        .desc = "WiFi STA/AP management",
        .start = wifi_svc_start,
        .stop = wifi_svc_stop,
        .is_running = wifi_svc_running,
        .default_enabled = true,
        .order = 10,
    };
    return svc_register(&d);
}

bool netcfg_is_connected(void) { return s_connected; }
bool netcfg_ap_active(void) { return s_ap_on; }
bool netcfg_have_creds(void) { return s_have_creds; }

void netcfg_get_ip(char *buf, size_t n)
{
    snprintf(buf, n, "%s", s_ip);
}

void netcfg_get_ap_ssid(char *buf, size_t n)
{
    snprintf(buf, n, "%s", s_ap_ssid);
}

void netcfg_get_sta_ssid(char *buf, size_t n)
{
    snprintf(buf, n, "%s", s_sta_ssid);
}

int netcfg_get_rssi(void) { return s_rssi; }

const char *netcfg_status_str(void)
{
    if (s_connected) {
        return "connected";
    }
    if (s_running && s_have_creds) {
        return "connecting";
    }
    if (s_running) {
        return "ap";
    }
    return "stopped";
}

esp_err_t netcfg_set_ap(bool on)
{
    s_ap_forced = on;
    save_ap_forced(on);
    if (!s_running) {
        return ESP_OK;
    }
    return apply_ap(on);
}

esp_err_t netcfg_connect(const char *ssid, const char *pass, bool persist)
{
    if (!ssid || !*ssid) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_running) {
        esp_err_t err = svc_start("wifi");
        if (err != ESP_OK) {
            return err;
        }
    }
    strlcpy(s_sta_ssid, ssid, sizeof(s_sta_ssid));
    strlcpy(s_sta_pass, pass ? pass : "", sizeof(s_sta_pass));
    s_have_creds = true;
    if (persist) {
        save_creds(s_sta_ssid, s_sta_pass);
    }
    wifi_config_t sta = {0};
    size_t sl = strlen(s_sta_ssid);
    if (sl > sizeof(sta.sta.ssid)) sl = sizeof(sta.sta.ssid);
    memcpy(sta.sta.ssid, s_sta_ssid, sl);
    size_t pl = strlen(s_sta_pass);
    if (pl > sizeof(sta.sta.password) - 1) pl = sizeof(sta.sta.password) - 1;
    memcpy(sta.sta.password, s_sta_pass, pl);
    sta.sta.threshold.authmode = pl ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    esp_wifi_set_config(WIFI_IF_STA, &sta);
    s_retries = 0;
    s_last_retry_us = 0;
    esp_wifi_disconnect();
    esp_wifi_connect();
    ESP_LOGI(TAG, "connecting to '%s'", s_sta_ssid);
    return ESP_OK;
}

esp_err_t netcfg_disconnect(void)
{
    s_have_creds = false;
    s_connected = false;
    s_ip[0] = 0;
    if (s_running) {
        esp_wifi_disconnect();
    }
    return ESP_OK;
}

esp_err_t netcfg_forget(void)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "ssid");
        nvs_erase_key(h, "pass");
        nvs_commit(h);
        nvs_close(h);
    }
    return netcfg_disconnect();
}

esp_err_t netcfg_scan(char *out, size_t out_len)
{
    if (!s_running) {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_scan_config_t cfg = {0};
    esp_err_t err = esp_wifi_scan_start(&cfg, true);
    if (err != ESP_OK) {
        return err;
    }
    uint16_t num = 0;
    esp_wifi_scan_get_ap_num(&num);
    if (num > 16) {
        num = 16;
    }
    wifi_ap_record_t recs[16];
    esp_wifi_scan_get_ap_records(&num, recs);
    size_t off = 0;
    off += snprintf(out + off, out_len - off, "%-24s %5s %3s %s\n", "SSID", "RSSI", "CH", "AUTH");
    for (int i = 0; i < num && off < out_len; i++) {
        off += snprintf(out + off, out_len - off, "%-24s %5d %3d %s\n", (char *)recs[i].ssid,
                        recs[i].rssi, recs[i].primary, auth_str(recs[i].authmode));
    }
    return ESP_OK;
}
