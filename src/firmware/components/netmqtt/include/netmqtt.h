#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

esp_err_t netmqtt_init(void);
/* Start the MQTT client if a broker is configured. Call after lwIP/netif init. */
esp_err_t netmqtt_start(void);
esp_err_t netmqtt_set_config(const char *uri, const char *user, const char *pass);
void netmqtt_get_config(char *uri, size_t uri_cap);
bool netmqtt_is_connected(void);
/* returns >= 0 message id, -1 not configured, -2 not connected, other < 0 error */
int netmqtt_publish(const char *topic, const char *data, int len);
