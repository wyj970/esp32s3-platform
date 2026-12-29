#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef struct {
    const char *name;
    const char *desc;
    esp_err_t (*start)(void);
    esp_err_t (*stop)(void);
    bool (*is_running)(void);
    bool default_enabled;
    int order; /* lower starts first */
} svc_desc_t;

esp_err_t svc_register(const svc_desc_t *d);
int svc_count(void);
const svc_desc_t *svc_get(int idx);
const svc_desc_t *svc_find(const char *name);

esp_err_t svc_start(const char *name);
esp_err_t svc_stop(const char *name);
esp_err_t svc_restart(const char *name);
bool svc_is_running(const char *name);

bool svc_is_enabled(const char *name);
esp_err_t svc_set_enabled(const char *name, bool en);

/* Start all enabled services in ascending order. */
void svc_boot_start(void);
