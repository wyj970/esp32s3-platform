cmake_minimum_required(VERSION 3.16)
idf_component_register(SRCS "appstore.c"
                    INCLUDE_DIRS "include"
                    REQUIRES mbedtls lwip nvs_flash svc shell esp_timer esp_hw_support ed25519 json esp_http_client freertos log esp_common)
