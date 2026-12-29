#include "svc.h"

#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "svc";
#define SVC_MAX 24
#define SVC_NVS_NS "svc"

typedef struct {
    const svc_desc_t *d;
    bool running;
} svc_slot_t;

static svc_slot_t s_slots[SVC_MAX];
static int s_count;
static SemaphoreHandle_t s_lock;

static void svc_lock(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void svc_unlock(void)
{
    xSemaphoreGive(s_lock);
}

esp_err_t svc_register(const svc_desc_t *d)
{
    if (!d || !d->name || !d->start) {
        return ESP_ERR_INVALID_ARG;
    }
    svc_lock();
    if (svc_find(d->name)) {
        svc_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (s_count >= SVC_MAX) {
        svc_unlock();
        return ESP_ERR_NO_MEM;
    }
    s_slots[s_count].d = d;
    s_slots[s_count].running = false;
    s_count++;
    svc_unlock();
    return ESP_OK;
}

int svc_count(void)
{
    return s_count;
}

const svc_desc_t *svc_get(int idx)
{
    if (idx < 0 || idx >= s_count) {
        return NULL;
    }
    return s_slots[idx].d;
}

static svc_slot_t *find_slot(const char *name)
{
    if (!name) {
        return NULL;
    }
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_slots[i].d->name, name) == 0) {
            return &s_slots[i];
        }
    }
    return NULL;
}

const svc_desc_t *svc_find(const char *name)
{
    svc_slot_t *s = find_slot(name);
    return s ? s->d : NULL;
}

static bool slot_running(svc_slot_t *s)
{
    if (s->d->is_running) {
        return s->d->is_running();
    }
    return s->running;
}

bool svc_is_running(const char *name)
{
    svc_lock();
    svc_slot_t *s = find_slot(name);
    bool r = s ? slot_running(s) : false;
    svc_unlock();
    return r;
}

esp_err_t svc_start(const char *name)
{
    svc_lock();
    svc_slot_t *s = find_slot(name);
    if (!s) {
        svc_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    if (slot_running(s)) {
        svc_unlock();
        return ESP_OK;
    }
    esp_err_t err = s->d->start();
    if (err == ESP_OK) {
        s->running = true;
    }
    svc_unlock();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "started %s", name);
    } else {
        ESP_LOGE(TAG, "start %s failed: %s", name, esp_err_to_name(err));
    }
    return err;
}

esp_err_t svc_stop(const char *name)
{
    svc_lock();
    svc_slot_t *s = find_slot(name);
    if (!s) {
        svc_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    if (s->d->stop && slot_running(s)) {
        esp_err_t err = s->d->stop();
        if (err != ESP_OK) {
            svc_unlock();
            return err;
        }
    }
    s->running = false;
    svc_unlock();
    ESP_LOGI(TAG, "stopped %s", name);
    return ESP_OK;
}

esp_err_t svc_restart(const char *name)
{
    esp_err_t err = svc_stop(name);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        return err;
    }
    return svc_start(name);
}

bool svc_is_enabled(const char *name)
{
    svc_slot_t *s = find_slot(name);
    if (!s) {
        return false;
    }
    nvs_handle_t h;
    bool en = s->d->default_enabled;
    if (nvs_open(SVC_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, name, &v) == ESP_OK) {
            en = (v != 0);
        }
        nvs_close(h);
    }
    return en;
}

esp_err_t svc_set_enabled(const char *name, bool en)
{
    if (!svc_find(name)) {
        return ESP_ERR_NOT_FOUND;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(SVC_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, name, en ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

void svc_boot_start(void)
{
    /* insertion-sort slot indices by order */
    int idx[SVC_MAX];
    for (int i = 0; i < s_count; i++) {
        idx[i] = i;
    }
    for (int i = 1; i < s_count; i++) {
        int k = idx[i];
        int j = i - 1;
        while (j >= 0 && s_slots[idx[j]].d->order > s_slots[k].d->order) {
            idx[j + 1] = idx[j];
            j--;
        }
        idx[j + 1] = k;
    }
    for (int i = 0; i < s_count; i++) {
        const svc_desc_t *d = s_slots[idx[i]].d;
        if (svc_is_enabled(d->name)) {
            svc_start(d->name);
        }
    }
}
