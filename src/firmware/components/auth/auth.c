#include "auth.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "shell.h"

static const char *TAG = "auth";

#define AUTH_NS "auth"
#define AUTH_KEY "users"
#define AUTH_DB_MAGIC 0x41555448u /* "AUTH" */
#define AUTH_DB_VERSION 1
#define AUTH_DEFAULT_ADMIN "admin"
#define AUTH_DEFAULT_PW "esp32s3"

typedef struct {
    uint8_t used;
    uint8_t role;
    char name[AUTH_NAME_MAX + 1];
    uint8_t salt[16];
    uint8_t hash[32];
} auth_rec_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    auth_rec_t users[AUTH_MAX_USERS];
} auth_db_t;

static auth_db_t s_db;
static bool s_loaded;
static SemaphoreHandle_t s_lock;

static void lock(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

static void hash_pw(const uint8_t salt[16], const char *pw, uint8_t out[32])
{
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, salt, 16);
    mbedtls_sha256_update(&ctx, (const uint8_t *)pw, strlen(pw));
    mbedtls_sha256_finish(&ctx, out);
    mbedtls_sha256_free(&ctx);
}

static void set_record_password(auth_rec_t *r, const uint8_t salt[16], const char *pw)
{
    memcpy(r->salt, salt, 16);
    hash_pw(r->salt, pw, r->hash);
}

static void gen_record_password(auth_rec_t *r, const char *pw)
{
    uint8_t salt[16];
    esp_fill_random(salt, sizeof(salt));
    set_record_password(r, salt, pw);
}

static auth_rec_t *find_rec(const char *name)
{
    if (!name || !name[0]) return NULL;
    for (int i = 0; i < AUTH_MAX_USERS; i++) {
        if (s_db.users[i].used && strcmp(s_db.users[i].name, name) == 0) {
            return &s_db.users[i];
        }
    }
    return NULL;
}

static esp_err_t save_db_locked(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(AUTH_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, AUTH_KEY, &s_db, sizeof(s_db));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static int admin_count_locked(void)
{
    int n = 0;
    for (int i = 0; i < AUTH_MAX_USERS; i++) {
        if (s_db.users[i].used && s_db.users[i].role == AUTH_ROLE_ADMIN) n++;
    }
    return n;
}

/* First-boot / migration: create admin user, reusing the legacy ssh/pass blob if present. */
static void bootstrap_locked(void)
{
    memset(&s_db, 0, sizeof(s_db));
    s_db.magic = AUTH_DB_MAGIC;
    s_db.version = AUTH_DB_VERSION;
    auth_rec_t *adm = &s_db.users[0];
    adm->used = 1;
    adm->role = AUTH_ROLE_ADMIN;
    strlcpy(adm->name, AUTH_DEFAULT_ADMIN, sizeof(adm->name));

    uint8_t legacy[48];
    size_t blen = sizeof(legacy);
    bool migrated = false;
    nvs_handle_t h;
    if (nvs_open("ssh", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "pass", legacy, &blen) == ESP_OK && blen == sizeof(legacy)) {
            memcpy(adm->salt, legacy, 16);
            memcpy(adm->hash, legacy + 16, 32);
            migrated = true;
        }
        nvs_close(h);
    }
    if (!migrated) {
        gen_record_password(adm, AUTH_DEFAULT_PW);
        ESP_LOGW(TAG, "no users configured, created default admin/%s (change it with 'passwd')",
                 AUTH_DEFAULT_PW);
    } else {
        ESP_LOGI(TAG, "migrated legacy SSH password to user 'admin'");
    }
    save_db_locked();
}

static void ensure_loaded(void)
{
    lock();
    if (s_loaded) {
        unlock();
        return;
    }
    auth_db_t tmp;
    size_t len = sizeof(tmp);
    bool ok = false;
    nvs_handle_t h;
    if (nvs_open(AUTH_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, AUTH_KEY, &tmp, &len) == ESP_OK && len == sizeof(tmp) &&
            tmp.magic == AUTH_DB_MAGIC && tmp.version == AUTH_DB_VERSION) {
            memcpy(&s_db, &tmp, sizeof(s_db));
            ok = true;
        }
        nvs_close(h);
    }
    if (!ok) {
        bootstrap_locked();
    }
    s_loaded = true;
    unlock();
}

bool auth_user_valid(const char *user)
{
    if (!user) return false;
    size_t n = strlen(user);
    if (n == 0 || n > AUTH_NAME_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = user[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

static bool pw_valid(const char *pw)
{
    if (!pw) return false;
    size_t n = strlen(pw);
    return n >= AUTH_PW_MIN && n <= AUTH_PW_MAX;
}

int auth_check(const char *user, const char *pw, int *role_out)
{
    if (!user || !pw) return -1;
    ensure_loaded();
    lock();
    int rc = -1;
    auth_rec_t *r = find_rec(user);
    if (r) {
        uint8_t h[32];
        hash_pw(r->salt, pw, h);
        uint8_t diff = 0;
        for (int i = 0; i < 32; i++) diff |= h[i] ^ r->hash[i];
        if (diff == 0) {
            rc = 0;
            if (role_out) *role_out = r->role;
        }
    }
    unlock();
    return rc;
}

int auth_role_of(const char *user)
{
    ensure_loaded();
    lock();
    auth_rec_t *r = find_rec(user);
    int role = r ? r->role : -1;
    unlock();
    return role;
}

bool auth_exists(const char *user)
{
    return auth_role_of(user) >= 0;
}

int auth_count(void)
{
    ensure_loaded();
    lock();
    int n = 0;
    for (int i = 0; i < AUTH_MAX_USERS; i++) {
        if (s_db.users[i].used) n++;
    }
    unlock();
    return n;
}

void auth_get(int idx, char *name, size_t ncap, int *role)
{
    if (name && ncap) name[0] = 0;
    if (role) *role = -1;
    if (idx < 0) return;
    ensure_loaded();
    lock();
    int n = 0;
    for (int i = 0; i < AUTH_MAX_USERS; i++) {
        if (!s_db.users[i].used) continue;
        if (n == idx) {
            if (name && ncap) strlcpy(name, s_db.users[i].name, ncap);
            if (role) *role = s_db.users[i].role;
            break;
        }
        n++;
    }
    unlock();
}

const char *auth_role_name(int role)
{
    return role == AUTH_ROLE_ADMIN ? "admin" : "user";
}

esp_err_t auth_add(const char *user, const char *pw, int role)
{
    if (!auth_user_valid(user) || !pw_valid(pw) || (role != AUTH_ROLE_USER && role != AUTH_ROLE_ADMIN)) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_loaded();
    lock();
    esp_err_t err = ESP_OK;
    if (find_rec(user)) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        int free_idx = -1;
        for (int i = 0; i < AUTH_MAX_USERS; i++) {
            if (!s_db.users[i].used) {
                free_idx = i;
                break;
            }
        }
        if (free_idx < 0) {
            err = ESP_ERR_NO_MEM;
        } else {
            auth_rec_t *r = &s_db.users[free_idx];
            memset(r, 0, sizeof(*r));
            r->used = 1;
            r->role = (uint8_t)role;
            strlcpy(r->name, user, sizeof(r->name));
            gen_record_password(r, pw);
            err = save_db_locked();
            if (err != ESP_OK) {
                memset(r, 0, sizeof(*r));
            }
        }
    }
    unlock();
    return err;
}

esp_err_t auth_del(const char *user)
{
    ensure_loaded();
    lock();
    esp_err_t err = ESP_OK;
    auth_rec_t *r = find_rec(user);
    if (!r) {
        err = ESP_ERR_NOT_FOUND;
    } else if (r->role == AUTH_ROLE_ADMIN && admin_count_locked() <= 1) {
        err = ESP_ERR_INVALID_STATE; /* refuse to delete the last admin */
    } else {
        auth_rec_t backup = *r;
        memset(r, 0, sizeof(*r));
        err = save_db_locked();
        if (err != ESP_OK) *r = backup;
    }
    unlock();
    return err;
}

esp_err_t auth_set_password(const char *user, const char *pw)
{
    if (!pw_valid(pw)) return ESP_ERR_INVALID_ARG;
    ensure_loaded();
    lock();
    esp_err_t err = ESP_OK;
    auth_rec_t *r = find_rec(user);
    if (!r) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        auth_rec_t backup = *r;
        gen_record_password(r, pw);
        err = save_db_locked();
        if (err != ESP_OK) *r = backup;
    }
    unlock();
    return err;
}

bool auth_is_default_admin_password(void)
{
    return auth_check(AUTH_DEFAULT_ADMIN, AUTH_DEFAULT_PW, NULL) == 0;
}

/* ------------------------------------------------------------------ */
/* `user` command (admin only)                                         */
/* ------------------------------------------------------------------ */

static int cmd_user(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: user list | add <name> <password> [admin|user] | del <name> | passwd <name> <new-password>\n");
        return 1;
    }
    if (strcmp(argv[1], "list") == 0) {
        int n = auth_count();
        shell_ctx_printf(ctx, "%-12s %-8s %s\n", "USER", "ROLE", "NOTE");
        for (int i = 0; i < n; i++) {
            char name[32] = "";
            int role = 0;
            auth_get(i, name, sizeof(name), &role);
            const char *note = "";
            if (strcmp(name, AUTH_DEFAULT_ADMIN) == 0 && auth_is_default_admin_password()) {
                note = "default password in use";
            }
            shell_ctx_printf(ctx, "%-12s %-8s %s\n", name, auth_role_name(role), note);
        }
        shell_ctx_printf(ctx, "%d user(s)\n", n);
        return 0;
    }
    if (strcmp(argv[1], "add") == 0 && argc >= 4) {
        const char *user = argv[2];
        const char *pw = argv[3];
        int role = AUTH_ROLE_USER;
        if (argc >= 5) {
            if (strcmp(argv[4], "admin") == 0) {
                role = AUTH_ROLE_ADMIN;
            } else if (strcmp(argv[4], "user") == 0) {
                role = AUTH_ROLE_USER;
            } else {
                shell_ctx_puts(ctx, "role must be 'admin' or 'user'\n");
                return 1;
            }
        }
        esp_err_t e = auth_add(user, pw, role);
        if (e == ESP_OK) {
            shell_ctx_printf(ctx, "added user '%s' (%s)\n", user, auth_role_name(role));
            return 0;
        }
        shell_ctx_printf(ctx, "add failed: %s\n",
                         e == ESP_ERR_INVALID_ARG ? "invalid name/password (name: 1-15 [A-Za-z0-9_-], password: 4-64 chars)"
                         : e == ESP_ERR_INVALID_STATE ? "user already exists"
                         : e == ESP_ERR_NO_MEM ? "user table full (max 8)"
                         : esp_err_to_name(e));
        return 1;
    }
    if (strcmp(argv[1], "del") == 0 && argc >= 3) {
        const char *user = argv[2];
        if (ctx->username && strcmp(ctx->username, user) == 0) {
            shell_ctx_puts(ctx, "cannot delete the currently logged-in user\n");
            return 1;
        }
        esp_err_t e = auth_del(user);
        if (e == ESP_OK) {
            shell_ctx_printf(ctx, "deleted user '%s'\n", user);
            return 0;
        }
        shell_ctx_printf(ctx, "del failed: %s\n",
                         e == ESP_ERR_NOT_FOUND ? "no such user"
                         : e == ESP_ERR_INVALID_STATE ? "cannot delete the last admin"
                         : esp_err_to_name(e));
        return 1;
    }
    if (strcmp(argv[1], "passwd") == 0 && argc >= 4) {
        esp_err_t e = auth_set_password(argv[2], argv[3]);
        if (e == ESP_OK) {
            shell_ctx_printf(ctx, "password updated for '%s'\n", argv[2]);
            return 0;
        }
        shell_ctx_printf(ctx, "passwd failed: %s\n",
                         e == ESP_ERR_NOT_FOUND ? "no such user"
                         : e == ESP_ERR_INVALID_ARG ? "password must be 4-64 chars"
                         : esp_err_to_name(e));
        return 1;
    }
    shell_ctx_puts(ctx, "usage: user list | add <name> <password> [admin|user] | del <name> | passwd <name> <new-password>\n");
    return 1;
}

static const shell_cmd_t s_user_cmd = {
    .name = "user",
    .help = "manage users and roles (admin only)",
    .hint = "<list|add|del|passwd>",
    .fn = cmd_user,
    .min_role = AUTH_ROLE_ADMIN,
};

esp_err_t auth_init(void)
{
    ensure_loaded();
    static bool registered;
    if (!registered) {
        registered = true;
        shell_register(&s_user_cmd);
    }
    ESP_LOGI(TAG, "auth ready: %d user(s)", auth_count());
    return ESP_OK;
}
