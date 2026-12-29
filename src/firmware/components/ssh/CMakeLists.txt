cmake_minimum_required(VERSION 3.16)
idf_component_register(SRCS "ssh_server.c" "sftp_server.c"
                    INCLUDE_DIRS "include"
                    REQUIRES mbedtls lwip nvs_flash svc shell auth esp_timer esp_hw_support freertos log esp_common)
