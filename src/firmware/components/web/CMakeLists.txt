cmake_minimum_required(VERSION 3.16)
idf_component_register(SRCS "web_server.c"
                    INCLUDE_DIRS "include"
                    REQUIRES esp_http_server svc netcfg appstore otamgr app_update esp_timer esp_system lwip esp_driver_gpio spi_flash esp_hw_support heap)

