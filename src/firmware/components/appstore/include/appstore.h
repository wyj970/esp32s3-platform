#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t appstore_init(void);

/* repo cache */
esp_err_t appstore_repo_update(char *errbuf, size_t errlen);
void appstore_get_repo_url(char *out, size_t cap);
esp_err_t appstore_set_repo_url(const char *url);

/* package operations */
esp_err_t appstore_install(const char *name, char *errbuf, size_t errlen);
esp_err_t appstore_remove(const char *name, char *errbuf, size_t errlen);
esp_err_t appstore_upgrade_all(int *installed_cnt, char *errbuf, size_t errlen);
int appstore_list_installed(char *out, size_t cap); /* formatted text */

/* ed25519 public key management (hex) */
void appstore_get_pubkey_hex(char *out, size_t cap);
esp_err_t appstore_set_pubkey_hex(const char *hex);
esp_err_t appstore_clear_pubkey(void);

/* JSON for the web store */
const char *appstore_store_json(void);
