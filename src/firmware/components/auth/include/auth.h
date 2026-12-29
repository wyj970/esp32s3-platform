#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define AUTH_ROLE_USER 0
#define AUTH_ROLE_ADMIN 1
#define AUTH_MAX_USERS 8
#define AUTH_NAME_MAX 15
#define AUTH_PW_MIN 4
#define AUTH_PW_MAX 64

/* Load user table from NVS (creates default admin/esp32s3 or migrates legacy ssh/pass on first use)
 * and register the admin-only `user` shell command. */
esp_err_t auth_init(void);

/* Returns 0 on success and writes the role; -1 if user unknown or password wrong. role_out may be NULL. */
int auth_check(const char *user, const char *pw, int *role_out);

int auth_role_of(const char *user); /* -1 not found, else AUTH_ROLE_* */
bool auth_exists(const char *user);
int auth_count(void);
void auth_get(int idx, char *name, size_t ncap, int *role);
const char *auth_role_name(int role);
bool auth_user_valid(const char *user);

esp_err_t auth_add(const char *user, const char *pw, int role);
esp_err_t auth_del(const char *user);
esp_err_t auth_set_password(const char *user, const char *pw);
bool auth_is_default_admin_password(void);
