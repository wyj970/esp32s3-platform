#pragma once

#include <stdbool.h>
#include "esp_err.h"

esp_err_t ssh_init(void);

const char *ssh_fingerprint_hex(void);
const char *ssh_fingerprint_base64(void);

int ssh_get_port(void);
esp_err_t ssh_set_port(int port);

esp_err_t ssh_set_password(const char *pw);
bool ssh_verify_password(const char *pw);
bool ssh_has_custom_password(void);
