#pragma once
#include <stdbool.h>
#include "esp_err.h"

esp_err_t web_init(void);
bool web_is_running(void);
