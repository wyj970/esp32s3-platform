#include "otamgr.h"

#include <stdio.h>
#include <string.h>

#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"

#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

static const char *TAG = "otamgr";

static void err_set(char *err, size_t errlen, const char *msg)
{
    if (err && errlen) snprintf(err, errlen, "%s", msg);
}

esp_err_t otamgr_update_from_url(const char *url, otamgr_progress_fn progress, void *user, char *err,
                                 size_t errlen)
{
    if (!url || !url[0]) {
        err_set(err, errlen, "empty url");
        return ESP_ERR_INVALID_ARG;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        err_set(err, errlen, "no OTA partition");
        return ESP_ERR_NOT_FOUND;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .keep_alive_enable = false,
    };
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        err_set(err, errlen, "http client init failed");
        return ESP_FAIL;
    }
    esp_err_t e = esp_http_client_open(client, 0);
    if (e != ESP_OK) {
        if (err && errlen) snprintf(err, errlen, "connect failed: %s", esp_err_to_name(e));
        esp_http_client_cleanup(client);
        return e;
    }
    int64_t content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        if (err && errlen) snprintf(err, errlen, "http status %d", status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    if (content_len <= 0 || content_len > (int64_t)part->size) {
        if (err && errlen) snprintf(err, errlen, "bad content length %lld (max %u)", (long long)content_len,
                                    (unsigned)part->size);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_INVALID_SIZE;
    }
    esp_ota_handle_t handle = 0;
    e = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (e != ESP_OK) {
        if (err && errlen) snprintf(err, errlen, "ota_begin failed: %s", esp_err_to_name(e));
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return e;
    }
    uint8_t buf[2048];
    int64_t total = 0;
    int last_pct = -1;
    while (total < content_len) {
        int r = esp_http_client_read(client, (char *)buf, sizeof(buf));
        if (r < 0) {
            e = ESP_FAIL;
            err_set(err, errlen, "download read error");
            break;
        }
        if (r == 0) break;
        e = esp_ota_write(handle, buf, r);
        if (e != ESP_OK) {
            if (err && errlen) snprintf(err, errlen, "ota_write failed: %s", esp_err_to_name(e));
            break;
        }
        total += r;
        int pct = (int)(total * 100 / content_len);
        if (progress && pct / 10 != last_pct / 10) {
            last_pct = pct;
            progress(pct, user);
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (e != ESP_OK || total != content_len) {
        esp_ota_abort(handle);
        if (e == ESP_OK) {
            if (err && errlen) snprintf(err, errlen, "incomplete image (%lld/%lld)", (long long)total,
                                        (long long)content_len);
        }
        return e == ESP_OK ? ESP_FAIL : e;
    }
    e = esp_ota_end(handle);
    if (e != ESP_OK) {
        if (err && errlen) snprintf(err, errlen, "ota_end failed: %s", esp_err_to_name(e));
        return e;
    }
    e = esp_ota_set_boot_partition(part);
    if (e != ESP_OK) {
        if (err && errlen) snprintf(err, errlen, "set_boot_partition failed: %s", esp_err_to_name(e));
        return e;
    }
    ESP_LOGI(TAG, "OTA image written to %s (%lld bytes)", part->label, (long long)total);
    return ESP_OK;
}

void otamgr_status(char *running, size_t rcap, char *boot, size_t bcap, char *next, size_t ncap)
{
    const esp_partition_t *r = esp_ota_get_running_partition();
    const esp_partition_t *b = esp_ota_get_boot_partition();
    const esp_partition_t *n = esp_ota_get_next_update_partition(NULL);
    if (running && rcap) snprintf(running, rcap, "%s", r ? r->label : "?");
    if (boot && bcap) snprintf(boot, bcap, "%s", b ? b->label : "?");
    if (next && ncap) snprintf(next, ncap, "%s", n ? n->label : "(none)");
}
