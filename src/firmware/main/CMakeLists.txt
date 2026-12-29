idf_component_register(
    SRCS "main.c" "commands.c"
    INCLUDE_DIRS "."
    REQUIRES shell svc netcfg web ssh auth appstore wasmrt board logring netmqtt otamgr nvs_flash console esp_timer esp_system esp_hw_support
             esp_http_server esp_http_client app_update esp_wifi esp_event esp_netif
             mbedtls lwip esp_driver_gpio esp_driver_i2c joltwallet__littlefs log
)
