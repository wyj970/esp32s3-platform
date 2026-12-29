cmake_minimum_required(VERSION 3.16)
idf_component_register(SRCS "otamgr.c"
                    INCLUDE_DIRS "include"
                    REQUIRES app_update esp_http_client mbedtls log esp_common)
