cmake_minimum_required(VERSION 3.16)
idf_component_register(SRCS "wasmrt.c"
                    INCLUDE_DIRS "include"
                    REQUIRES shell svc board appstore netmqtt espressif__wasm-micro-runtime json pthread
                             esp_http_client esp_driver_gpio esp_driver_i2c esp_timer nvs_flash lwip mbedtls freertos log)
