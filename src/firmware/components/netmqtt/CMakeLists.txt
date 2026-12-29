cmake_minimum_required(VERSION 3.16)
idf_component_register(SRCS "netmqtt.c"
                    INCLUDE_DIRS "include"
                    REQUIRES mqtt nvs_flash shell freertos log esp_common)
