#pragma once

#include <stddef.h>
#include "esp_err.h"

typedef void (*otamgr_progress_fn)(int pct, void *user);

/* Download a firmware image from url and write it to the next OTA partition. */
esp_err_t otamgr_update_from_url(const char *url, otamgr_progress_fn progress, void *user,
                                 char *err, size_t errlen);

/* Partition labels: running / boot / next update */
void otamgr_status(char *running, size_t rcap, char *boot, size_t bcap, char *next, size_t ncap);
