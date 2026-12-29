#pragma once
#include "esp_err.h"
#include "driver/i2c_master.h"

/* Shared I2C master bus on SDA=GPIO41 / SCL=GPIO42 (bread-compact-wifi OLED pins). */
esp_err_t board_i2c_bus(i2c_master_bus_handle_t *bus);
