cmake_minimum_required(VERSION 3.16)
idf_component_register(SRCS "auth.c"
                    INCLUDE_DIRS "include"
                    REQUIRES nvs_flash mbedtls shell freertos esp_hw_support log esp_common)
