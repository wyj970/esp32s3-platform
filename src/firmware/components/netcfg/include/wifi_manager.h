#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

esp_err_t netcfg_init(void);

bool netcfg_is_connected(void);
bool netcfg_ap_active(void);
bool netcfg_have_creds(void);
void netcfg_get_ip(char *buf, size_t n);
void netcfg_get_ap_ssid(char *buf, size_t n);
void netcfg_get_sta_ssid(char *buf, size_t n);
int netcfg_get_rssi(void);
const char *netcfg_status_str(void);

esp_err_t netcfg_connect(const char *ssid, const char *pass, bool persist);
esp_err_t netcfg_disconnect(void);
esp_err_t netcfg_forget(void);
esp_err_t netcfg_set_ap(bool on);
esp_err_t netcfg_scan(char *out, size_t out_len);
