#include "appstore.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "ed25519.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "nvs.h"
#include "shell.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif
#include "mbedtls/sha256.h"

static const char *TAG = "appstore";

#define PKG_NVS_NS "pkg"
#define APPS_ROOT "/apps"
#define INDEX_PATH "/storage/repo_index.json"
#define TMP_PATH "/apps/.pkg.tmp"
#define PKG_MAX_SIZE (2 * 1024 * 1024)
#define INDEX_MAX_SIZE (128 * 1024)
#define STORE_JSON_MAX 8192

#define PKG_HEADER_SIZE 64
#define PKG_SIG_SIZE 64
#define PKG_FLAG_SIGNED 0x0001

typedef struct {
    char name[33];
    char version[24];
    char description[96];
    char author[48];
    char entry[64];
    char perms[128];
    bool autostart;
    bool web;
} pkg_info_t;

static char s_store_json[STORE_JSON_MAX];
static char s_tmp_err[128];

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void sha256_hex(const uint8_t *data, size_t len, char out[65])
{
    uint8_t d[32];
    mbedtls_sha256(data, len, d, 0);
    for (int i = 0; i < 32; i++) {
        snprintf(out + i * 2, 3, "%02x", d[i]);
    }
    out[64] = 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void err_set(char *err, size_t errlen, const char *fmt, ...)
{
    if (!err || errlen == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

void appstore_get_repo_url(char *out, size_t cap)
{
    out[0] = 0;
    nvs_handle_t h;
    size_t len = cap;
    if (nvs_open(PKG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_str(h, "repo", out, &len);
        nvs_close(h);
    }
}

esp_err_t appstore_set_repo_url(const char *url)
{
    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(PKG_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, "repo", url);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void appstore_get_pubkey_hex(char *out, size_t cap)
{
    out[0] = 0;
    uint8_t key[32];
    size_t len = sizeof(key);
    nvs_handle_t h;
    if (nvs_open(PKG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "pubkey", key, &len) == ESP_OK && len == 32) {
            for (int i = 0; i < 32 && (size_t)(i * 2 + 2) < cap; i++) {
                snprintf(out + i * 2, 3, "%02x", key[i]);
            }
        }
        nvs_close(h);
    }
}

esp_err_t appstore_set_pubkey_hex(const char *hex)
{
    if (!hex || strlen(hex) != 64) return ESP_ERR_INVALID_ARG;
    uint8_t key[32];
    for (int i = 0; i < 32; i++) {
        int hi = hexval(hex[i * 2]);
        int lo = hexval(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return ESP_ERR_INVALID_ARG;
        key[i] = (uint8_t)((hi << 4) | lo);
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(PKG_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, "pubkey", key, 32);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t appstore_clear_pubkey(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(PKG_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_erase_key(h, "pubkey");
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static bool path_safe(const char *p)
{
    if (!p || !*p || p[0] == '/') return false;
    const char *s = p;
    for (;;) {
        const char *e = strchr(s, '/');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        if (len == 0 || len > 100) return false;
        if (len == 1 && s[0] == '.') return false;
        if (len == 2 && s[0] == '.' && s[1] == '.') return false;
        if (memchr(s, '\\', len)) return false;
        if (!e) break;
        s = e + 1;
    }
    return strlen(p) < 200;
}

static void mkdir_parents(const char *full_path)
{
    char tmp[300];
    strlcpy(tmp, full_path, sizeof(tmp));
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

static void remove_tree(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char child[320];
            snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            remove_tree(child);
        }
        closedir(d);
    }
    rmdir(path);
}

static char *read_file_all(const char *path, size_t *out_len, size_t max_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || (size_t)sz > max_len) {
        fclose(f);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t r = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[r] = 0;
    if (out_len) *out_len = r;
    return buf;
}

/* ------------------------------------------------------------------ */
/* HTTP                                                                */
/* ------------------------------------------------------------------ */

static esp_err_t http_get_buf(const char *url, char *buf, size_t cap, size_t *out_len, char *err,
                              size_t errlen)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .buffer_size = 2048,
        .keep_alive_enable = false,
    };
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        err_set(err, errlen, "http init failed");
        return ESP_FAIL;
    }
    esp_err_t e = esp_http_client_open(c, 0);
    if (e != ESP_OK) {
        err_set(err, errlen, "connect failed: %s", esp_err_to_name(e));
        esp_http_client_cleanup(c);
        return e;
    }
    esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        err_set(err, errlen, "http status %d", status);
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return ESP_FAIL;
    }
    size_t total = 0;
    while (total + 1 < cap) {
        int r = esp_http_client_read(c, buf + total, (int)(cap - 1 - total));
        if (r < 0) {
            e = ESP_FAIL;
            break;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    buf[total] = 0;
    if (out_len) *out_len = total;
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (e != ESP_OK) {
        err_set(err, errlen, "download failed");
    }
    return e;
}

static esp_err_t http_download(const char *url, const char *dest, char *err, size_t errlen)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 20000,
        .buffer_size = 4096,
        .keep_alive_enable = false,
    };
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        err_set(err, errlen, "http init failed");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "http client init ok, heap_ok=%d", (int)heap_caps_check_integrity_all(true));
    esp_err_t e = esp_http_client_open(c, 0);
    if (e != ESP_OK) {
        err_set(err, errlen, "connect failed: %s", esp_err_to_name(e));
        esp_http_client_cleanup(c);
        return e;
    }
    ESP_LOGI(TAG, "http connected");
    int64_t content_len = esp_http_client_fetch_headers(c);
    ESP_LOGI(TAG, "http headers: len=%lld status=%d", (long long)content_len,
             esp_http_client_get_status_code(c));
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        err_set(err, errlen, "http status %d", status);
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return ESP_FAIL;
    }
    if (content_len > PKG_MAX_SIZE) {
        err_set(err, errlen, "package too large (%lld > %d)", (long long)content_len, PKG_MAX_SIZE);
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return ESP_ERR_INVALID_SIZE;
    }
    ESP_LOGI(TAG, "opening temp file %s", dest);
    FILE *f = fopen(dest, "wb");
    if (!f) {
        err_set(err, errlen, "cannot create temp file");
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "temp file opened, heap_ok=%d", (int)heap_caps_check_integrity_all(true));
    uint8_t buf[2048];
    size_t total = 0;
    while (1) {
        int r = esp_http_client_read(c, (char *)buf, sizeof(buf));
        ESP_LOGI(TAG, "read -> %d, heap_ok=%d", r, (int)heap_caps_check_integrity_all(true));
        if (r < 0) {
            e = ESP_FAIL;
            err_set(err, errlen, "download read error");
            break;
        }
        if (r == 0) break;
        if (total + (size_t)r > PKG_MAX_SIZE) {
            e = ESP_ERR_INVALID_SIZE;
            err_set(err, errlen, "package too large");
            break;
        }
        if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) {
            e = ESP_FAIL;
            err_set(err, errlen, "write failed");
            break;
        }
        total += (size_t)r;
    }
    fclose(f);
    ESP_LOGI(TAG, "after fclose heap_ok=%d", (int)heap_caps_check_integrity_all(true));
    esp_http_client_close(c);
    ESP_LOGI(TAG, "after http_close heap_ok=%d", (int)heap_caps_check_integrity_all(true));
    esp_http_client_cleanup(c);
    ESP_LOGI(TAG, "after cleanup heap_ok=%d", (int)heap_caps_check_integrity_all(true));
    if (e == ESP_OK && content_len > 0 && total != (size_t)content_len) {
        err_set(err, errlen, "incomplete download (%u/%lld)", (unsigned)total, (long long)content_len);
        e = ESP_FAIL;
    }
    return e;
}

/* ------------------------------------------------------------------ */
/* manifest / index helpers                                            */
/* ------------------------------------------------------------------ */

static bool json_bool(cJSON *root, const char *key)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsTrue(it);
}

static void json_str(cJSON *root, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(it) && it->valuestring) {
        strlcpy(out, it->valuestring, cap);
    }
}

static void json_perms(cJSON *root, char *out, size_t cap)
{
    out[0] = 0;
    size_t off = 0;
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "permissions");
    if (!cJSON_IsArray(arr)) return;
    cJSON *it;
    cJSON_ArrayForEach(it, arr)
    {
        if (!cJSON_IsString(it) || !it->valuestring) continue;
        off += snprintf(out + off, cap - off, "%s%s", off ? "," : "", it->valuestring);
        if (off >= cap - 2) break;
    }
}

static bool pkg_info_from_json(cJSON *root, pkg_info_t *info, char *err, size_t errlen)
{
    if (!cJSON_IsObject(root)) {
        err_set(err, errlen, "bad manifest json");
        return false;
    }
    memset(info, 0, sizeof(*info));
    json_str(root, "name", info->name, sizeof(info->name));
    json_str(root, "version", info->version, sizeof(info->version));
    json_str(root, "description", info->description, sizeof(info->description));
    json_str(root, "author", info->author, sizeof(info->author));
    json_str(root, "entry", info->entry, sizeof(info->entry));
    json_perms(root, info->perms, sizeof(info->perms));
    info->autostart = json_bool(root, "autostart");
    info->web = json_bool(root, "web");
    if (!info->name[0] || !info->version[0] || !path_safe(info->name) || strchr(info->name, '/')) {
        err_set(err, errlen, "manifest missing/invalid name or version");
        return false;
    }
    return true;
}

static cJSON *load_index(void)
{
    size_t len = 0;
    char *txt = read_file_all(INDEX_PATH, &len, INDEX_MAX_SIZE);
    if (!txt) return NULL;
    cJSON *root = cJSON_ParseWithLength(txt, len);
    free(txt);
    if (!root) return NULL;
    if (!cJSON_IsObject(root) || !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(root, "packages"))) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static cJSON *index_find(cJSON *root, const char *name)
{
    cJSON *pkgs = cJSON_GetObjectItemCaseSensitive(root, "packages");
    if (!cJSON_IsArray(pkgs)) return NULL;
    cJSON *it;
    cJSON_ArrayForEach(it, pkgs)
    {
        cJSON *n = cJSON_GetObjectItemCaseSensitive(it, "name");
        if (cJSON_IsString(n) && n->valuestring && strcmp(n->valuestring, name) == 0) {
            return it;
        }
    }
    return NULL;
}

static bool installed_read(const char *name, pkg_info_t *info)
{
    char path[160];
    snprintf(path, sizeof(path), APPS_ROOT "/%s/manifest.json", name);
    size_t len = 0;
    char *txt = read_file_all(path, &len, 4096);
    if (!txt) return false;
    cJSON *root = cJSON_ParseWithLength(txt, len);
    free(txt);
    if (!root) return false;
    bool ok = pkg_info_from_json(root, info, NULL, 0);
    cJSON_Delete(root);
    return ok;
}

/* ------------------------------------------------------------------ */
/* repo update                                                         */
/* ------------------------------------------------------------------ */

esp_err_t appstore_repo_update(char *err, size_t errlen)
{
    char repo[160] = "";
    appstore_get_repo_url(repo, sizeof(repo));
    if (!repo[0]) {
        err_set(err, errlen, "repo not set (use 'pkg repo <url>')");
        return ESP_ERR_INVALID_STATE;
    }
    char url[220];
    size_t rl = strlen(repo);
    if (rl && repo[rl - 1] == '/') repo[rl - 1] = 0;
    snprintf(url, sizeof(url), "%s/index.json", repo);
    size_t len = 0;
    char *buf = (char *)malloc(INDEX_MAX_SIZE);
    if (!buf) {
        err_set(err, errlen, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t e = http_get_buf(url, buf, INDEX_MAX_SIZE, &len, err, errlen);
    if (e != ESP_OK) {
        free(buf);
        return e;
    }
    cJSON *root = cJSON_ParseWithLength(buf, len);
    if (!root || !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(root, "packages"))) {
        cJSON_Delete(root);
        free(buf);
        err_set(err, errlen, "invalid index.json");
        return ESP_FAIL;
    }
    FILE *f = fopen(INDEX_PATH, "wb");
    if (!f) {
        cJSON_Delete(root);
        free(buf);
        err_set(err, errlen, "cannot write index cache");
        return ESP_FAIL;
    }
    fwrite(buf, 1, len, f);
    fclose(f);
    int n = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(root, "packages"));
    cJSON_Delete(root);
    free(buf);
    ESP_LOGI(TAG, "repo index updated: %d package(s)", n);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* install / remove                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    bool signed_pkg;
    uint16_t version;
    uint16_t flags;
    uint32_t manifest_len;
    uint32_t payload_len;
    const char *manifest;
    const uint8_t *payload;
    const uint8_t *signature;
    size_t total_len;
} pkg_view_t;

static bool pkg_parse_view(const uint8_t *buf, size_t len, pkg_view_t *v, char *err, size_t errlen)
{
    memset(v, 0, sizeof(*v));
    if (len < PKG_HEADER_SIZE + PKG_SIG_SIZE || memcmp(buf, "ESPK", 4) != 0) {
        err_set(err, errlen, "not an .espkg file");
        return false;
    }
    v->version = le16(buf + 4);
    v->flags = le16(buf + 6);
    v->manifest_len = le32(buf + 8);
    v->payload_len = le32(buf + 12);
    if (v->version != 1) {
        err_set(err, errlen, "unsupported espkg version %u", v->version);
        return false;
    }
    v->signed_pkg = (v->flags & PKG_FLAG_SIGNED) != 0;
    size_t need = PKG_HEADER_SIZE + (size_t)v->manifest_len + (size_t)v->payload_len +
                  (v->signed_pkg ? PKG_SIG_SIZE : 0);
    if (v->manifest_len == 0 || need != len) {
        err_set(err, errlen, "size mismatch (header expects %u, file %u)", (unsigned)need,
                (unsigned)len);
        return false;
    }
    v->manifest = (const char *)(buf + PKG_HEADER_SIZE);
    v->payload = buf + PKG_HEADER_SIZE + v->manifest_len;
    v->signature = v->signed_pkg ? buf + len - PKG_SIG_SIZE : NULL;
    v->total_len = len;
    /* payload sha256 */
    char want[65], got[65];
    for (int i = 0; i < 32; i++) {
        snprintf(want + i * 2, 3, "%02x", buf[16 + i]);
    }
    sha256_hex(v->payload, v->payload_len, got);
    if (strcmp(want, got) != 0) {
        err_set(err, errlen, "payload sha256 mismatch");
        return false;
    }
    return true;
}

static esp_err_t pkg_verify_signature(const pkg_view_t *v, const uint8_t *file, char *err,
                                      size_t errlen)
{
    if (!v->signed_pkg) {
        ESP_LOGW(TAG, "package is unsigned, skipping signature check");
        return ESP_OK;
    }
    uint8_t pk[32];
    size_t pklen = sizeof(pk);
    nvs_handle_t h;
    bool have_key = false;
    if (nvs_open(PKG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        have_key = (nvs_get_blob(h, "pubkey", pk, &pklen) == ESP_OK && pklen == 32);
        nvs_close(h);
    }
    if (!have_key) {
        err_set(err, errlen, "package is signed but no public key configured (pkg key set ...)");
        return ESP_ERR_INVALID_STATE;
    }
    size_t msg_len = v->total_len - PKG_SIG_SIZE;
    if (ed25519_verify(v->signature, file, msg_len, pk) != 0) {
        err_set(err, errlen, "Ed25519 signature verification failed");
        return ESP_ERR_INVALID_CRC;
    }
    return ESP_OK;
}

static esp_err_t pkg_install_entry(cJSON *entry, char *err, size_t errlen)
{
    char name[33] = "", version[24] = "", file[96] = "", sha_expect[65] = "";
    json_str(entry, "name", name, sizeof(name));
    json_str(entry, "version", version, sizeof(version));
    json_str(entry, "file", file, sizeof(file));
    json_str(entry, "sha256", sha_expect, sizeof(sha_expect));
    if (!name[0] || !file[0] || !version[0]) {
        err_set(err, errlen, "bad index entry");
        return ESP_ERR_INVALID_ARG;
    }
    char url[256];
    if (strncmp(file, "http://", 7) == 0 || strncmp(file, "https://", 8) == 0) {
        strlcpy(url, file, sizeof(url));
    } else {
        char repo[160] = "";
        appstore_get_repo_url(repo, sizeof(repo));
        size_t rl = strlen(repo);
        if (rl && repo[rl - 1] == '/') repo[rl - 1] = 0;
        snprintf(url, sizeof(url), "%s/%s", repo, file);
    }
    ESP_LOGI(TAG, "downloading %s", url);
    esp_err_t e = http_download(url, TMP_PATH, err, errlen);
    if (e != ESP_OK) {
        unlink(TMP_PATH);
        return e;
    }
    ESP_LOGI(TAG, "download done, heap_ok=%d", (int)heap_caps_check_integrity_all(true));
    size_t flen = 0;
    uint8_t *buf = (uint8_t *)read_file_all(TMP_PATH, &flen, PKG_MAX_SIZE);
    ESP_LOGI(TAG, "read temp file %u bytes, heap_ok=%d", (unsigned)flen,
             (int)heap_caps_check_integrity_all(true));
    unlink(TMP_PATH);
    ESP_LOGI(TAG, "unlink temp, heap_ok=%d", (int)heap_caps_check_integrity_all(true));
    if (!buf) {
        err_set(err, errlen, "out of memory reading package");
        return ESP_ERR_NO_MEM;
    }
    /* index file hash */
    if (sha_expect[0]) {
        char got[65];
        sha256_hex(buf, flen, got);
        if (strcmp(got, sha_expect) != 0) {
            free(buf);
            err_set(err, errlen, "package file sha256 mismatch vs index");
            return ESP_ERR_INVALID_CRC;
        }
    }
    pkg_view_t view;
    if (!pkg_parse_view(buf, flen, &view, err, errlen)) {
        free(buf);
        return ESP_ERR_INVALID_ARG;
    }
    e = pkg_verify_signature(&view, buf, err, errlen);
    if (e != ESP_OK) {
        free(buf);
        return e;
    }
    cJSON *manifest = cJSON_ParseWithLength(view.manifest, view.manifest_len);
    pkg_info_t info;
    bool mok = manifest && pkg_info_from_json(manifest, &info, err, errlen);
    if (manifest) cJSON_Delete(manifest);
    if (!mok) {
        free(buf);
        return ESP_ERR_INVALID_ARG;
    }
    if (strcmp(info.name, name) != 0) {
        free(buf);
        err_set(err, errlen, "manifest name '%s' != index name '%s'", info.name, name);
        return ESP_FAIL;
    }
    if (version[0] && strcmp(info.version, version) != 0) {
        ESP_LOGW(TAG, "manifest version %s != index version %s", info.version, version);
    }
    /* replace target dir */
    char root[128];
    snprintf(root, sizeof(root), APPS_ROOT "/%s", info.name);
    remove_tree(root);
    mkdir(root, 0755);
    /* extract payload archive: [u16 type][u16 path_len][u32 data_len][path][data] */
    const uint8_t *p = view.payload;
    size_t rem = view.payload_len;
    int files = 0;
    while (rem > 0) {
        if (rem < 8) {
            err_set(err, errlen, "truncated archive header");
            goto fail;
        }
        uint16_t type = le16(p);
        uint16_t path_len = le16(p + 2);
        uint32_t data_len = le32(p + 4);
        p += 8;
        rem -= 8;
        if (path_len == 0 || path_len > 120 || rem < (size_t)path_len + data_len) {
            err_set(err, errlen, "corrupt archive entry");
            goto fail;
        }
        char rel[128];
        memcpy(rel, p, path_len);
        rel[path_len] = 0;
        p += path_len;
        rem -= path_len;
        if (!path_safe(rel)) {
            err_set(err, errlen, "unsafe path in package: %s", rel);
            goto fail;
        }
        char full[280];
        snprintf(full, sizeof(full), "%s/%s", root, rel);
        if (type == 1) {
            mkdir_parents(full);
            mkdir(full, 0755);
        } else {
            mkdir_parents(full);
            FILE *f = fopen(full, "wb");
            if (!f) {
                err_set(err, errlen, "cannot write %s", full);
                goto fail;
            }
            size_t w = data_len ? fwrite(p, 1, data_len, f) : 0;
            fclose(f);
            if (w != data_len) {
                err_set(err, errlen, "short write %s", full);
                goto fail;
            }
            files++;
        }
        p += data_len;
        rem -= data_len;
    }
    /* save manifest copy */
    {
        char mpath[280];
        snprintf(mpath, sizeof(mpath), "%s/manifest.json", root);
        FILE *f = fopen(mpath, "wb");
        if (f) {
            fwrite(view.manifest, 1, view.manifest_len, f);
            fclose(f);
        }
    }
    free(buf);
    ESP_LOGI(TAG, "installed %s@%s (%d file(s), signed=%d)", info.name, info.version, files,
             view.signed_pkg);
    err_set(err, errlen, "installed %s@%s (%d files%s)", info.name, info.version, files,
            view.signed_pkg ? ", signed" : ", unsigned");
    return ESP_OK;

fail:
    free(buf);
    remove_tree(root);
    return ESP_FAIL;
}

esp_err_t appstore_install(const char *name, char *err, size_t errlen)
{
    if (!name || !path_safe(name) || strchr(name, '/')) {
        err_set(err, errlen, "invalid package name");
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *idx = load_index();
    if (!idx) {
        err_set(err, errlen, "no repo index; run 'pkg update' first");
        return ESP_ERR_NOT_FOUND;
    }
    cJSON *entry = index_find(idx, name);
    if (!entry) {
        cJSON_Delete(idx);
        err_set(err, errlen, "package '%s' not found in repo index", name);
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t e = pkg_install_entry(entry, err, errlen);
    cJSON_Delete(idx);
    return e;
}

esp_err_t appstore_remove(const char *name, char *err, size_t errlen)
{
    if (!name || !path_safe(name) || strchr(name, '/')) {
        err_set(err, errlen, "invalid package name");
        return ESP_ERR_INVALID_ARG;
    }
    char root[128];
    snprintf(root, sizeof(root), APPS_ROOT "/%s", name);
    struct stat st;
    if (stat(root, &st) != 0) {
        err_set(err, errlen, "package '%s' is not installed", name);
        return ESP_ERR_NOT_FOUND;
    }
    remove_tree(root);
    err_set(err, errlen, "removed %s", name);
    return ESP_OK;
}

esp_err_t appstore_upgrade_all(int *installed_cnt, char *err, size_t errlen)
{
    (void)err;
    (void)errlen;
    int cnt = 0;
    cJSON *idx = load_index();
    if (!idx) {
        return ESP_ERR_NOT_FOUND;
    }
    cJSON *pkgs = cJSON_GetObjectItemCaseSensitive(idx, "packages");
    cJSON *it;
    cJSON_ArrayForEach(it, pkgs)
    {
        char name[33] = "", version[24] = "";
        json_str(it, "name", name, sizeof(name));
        json_str(it, "version", version, sizeof(version));
        pkg_info_t info;
        if (name[0] && version[0] && installed_read(name, &info)) {
            if (strcmp(info.version, version) != 0) {
                char e2[128];
                if (pkg_install_entry(it, e2, sizeof(e2)) == ESP_OK) {
                    cnt++;
                } else {
                    ESP_LOGE(TAG, "upgrade %s failed: %s", name, e2);
                }
            }
        }
    }
    cJSON_Delete(idx);
    if (installed_cnt) *installed_cnt = cnt;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* listing                                                             */
/* ------------------------------------------------------------------ */

static int scan_installed(pkg_info_t *out, int max)
{
    int n = 0;
    DIR *d = opendir(APPS_ROOT);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < max) {
        if (e->d_name[0] == '.') continue;
        pkg_info_t info;
        if (installed_read(e->d_name, &info)) {
            out[n++] = info;
        }
    }
    closedir(d);
    return n;
}

int appstore_list_installed(char *out, size_t cap)
{
    pkg_info_t list[16];
    int n = scan_installed(list, 16);
    size_t off = 0;
    if (n == 0) {
        return snprintf(out, cap, "no packages installed\n");
    }
    off += snprintf(out + off, cap - off, "%-16s %-10s %-8s %s\n", "NAME", "VERSION", "AUTO", "DESC");
    for (int i = 0; i < n && off < cap; i++) {
        off += snprintf(out + off, cap - off, "%-16s %-10s %-8s %s\n", list[i].name, list[i].version,
                        list[i].autostart ? "yes" : "no", list[i].description);
    }
    return (int)off;
}

static int find_in_list(pkg_info_t *list, int n, const char *name)
{
    for (int i = 0; i < n; i++) {
        if (strcmp(list[i].name, name) == 0) return i;
    }
    return -1;
}

const char *appstore_store_json(void)
{
    char *b = s_store_json;
    size_t cap = sizeof(s_store_json);
    size_t off = 0;
    pkg_info_t inst[16];
    int ninst = scan_installed(inst, 16);
    off += snprintf(b + off, cap - off, "{\"packages\":[");
    cJSON *idx = load_index();
    if (idx) {
        cJSON *pkgs = cJSON_GetObjectItemCaseSensitive(idx, "packages");
        cJSON *it;
        bool first = true;
        cJSON_ArrayForEach(it, pkgs)
        {
            if (off > cap - 400) break;
            char name[33] = "", version[24] = "", desc[96] = "", author[48] = "", perms[128] = "";
            json_str(it, "name", name, sizeof(name));
            json_str(it, "version", version, sizeof(version));
            json_str(it, "description", desc, sizeof(desc));
            json_str(it, "author", author, sizeof(author));
            json_perms(it, perms, sizeof(perms));
            char iver[24] = "";
            int ii = find_in_list(inst, ninst, name);
            if (ii >= 0) strlcpy(iver, inst[ii].version, sizeof(iver));
            off += snprintf(b + off, cap - off,
                            "%s{\"name\":\"%s\",\"version\":\"%s\",\"description\":\"%s\","
                            "\"author\":\"%s\",\"permissions\":\"%s\",\"installed\":\"%s\","
                            "\"autostart\":%s,\"web\":%s}",
                            first ? "" : ",", name, version, desc, author, perms, iver,
                            json_bool(it, "autostart") ? "true" : "false",
                            json_bool(it, "web") ? "true" : "false");
            first = false;
        }
        cJSON_Delete(idx);
    }
    if (off > cap - 64) off = cap - 64;
    off += snprintf(b + off, cap - off, "],\"installed\":[");
    for (int i = 0; i < ninst && off < cap - 200; i++) {
        off += snprintf(b + off, cap - off,
                        "%s{\"name\":\"%s\",\"version\":\"%s\",\"description\":\"%s\","
                        "\"autostart\":%s,\"entry\":\"%s\"}",
                        i ? "," : "", inst[i].name, inst[i].version, inst[i].description,
                        inst[i].autostart ? "true" : "false", inst[i].entry);
    }
    snprintf(b + off, cap - off, "]}");
    return b;
}

/* ------------------------------------------------------------------ */
/* pkg command                                                         */
/* ------------------------------------------------------------------ */

static void print_entry(shell_ctx_t *ctx, cJSON *it)
{
    char name[33] = "", version[24] = "", desc[96] = "", author[48] = "", perms[128] = "",
         entry[64] = "";
    json_str(it, "name", name, sizeof(name));
    json_str(it, "version", version, sizeof(version));
    json_str(it, "description", desc, sizeof(desc));
    json_str(it, "author", author, sizeof(author));
    json_str(it, "entry", entry, sizeof(entry));
    json_perms(it, perms, sizeof(perms));
    pkg_info_t inst;
    bool is_inst = installed_read(name, &inst);
    shell_ctx_printf(ctx, "%s@%s%s\n", name, version,
                     is_inst ? (strcmp(inst.version, version) ? "  [installed:upgrade]" : "  [installed]")
                             : "");
    shell_ctx_printf(ctx, "  desc: %s\n", desc);
    shell_ctx_printf(ctx, "  author: %s  autostart: %s  web: %s\n", author,
                     json_bool(it, "autostart") ? "yes" : "no", json_bool(it, "web") ? "yes" : "no");
    shell_ctx_printf(ctx, "  permissions: %s\n", perms[0] ? perms : "-");
    if (entry[0]) shell_ctx_printf(ctx, "  entry: %s\n", entry);
    cJSON *size = cJSON_GetObjectItemCaseSensitive(it, "size");
    if (cJSON_IsNumber(size)) shell_ctx_printf(ctx, "  size: %d bytes\n", size->valueint);
}

static int cmd_pkg(shell_ctx_t *ctx, int argc, char **argv)
{
    char err[128] = "";
    if (argc < 2) {
        shell_ctx_puts(ctx,
                       "usage: pkg update|list|search <kw>|info <name>|install <name>|remove <name>|"
                       "upgrade|repo [url]|key [show|set <hex>|clear]\n");
        return 1;
    }
    const char *sub = argv[1];
    if (strcmp(sub, "update") == 0) {
        if (appstore_repo_update(err, sizeof(err)) != ESP_OK) {
            shell_ctx_printf(ctx, "update failed: %s\n", err);
            return 1;
        }
        cJSON *idx = load_index();
        int n = idx ? cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(idx, "packages")) : 0;
        cJSON_Delete(idx);
        shell_ctx_printf(ctx, "repo index updated: %d package(s)\n", n);
        return 0;
    }
    if (strcmp(sub, "list") == 0) {
        static char buf[1024];
        appstore_list_installed(buf, sizeof(buf));
        shell_ctx_puts(ctx, buf);
        return 0;
    }
    if (strcmp(sub, "search") == 0) {
        if (argc < 3) {
            shell_ctx_puts(ctx, "usage: pkg search <keyword>\n");
            return 1;
        }
        cJSON *idx = load_index();
        if (!idx) {
            shell_ctx_puts(ctx, "no repo index; run 'pkg update' first\n");
            return 1;
        }
        char kw[64];
        strlcpy(kw, argv[2], sizeof(kw));
        for (char *p = kw; *p; p++) {
            if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        }
        cJSON *it;
        int found = 0;
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(idx, "packages"))
        {
            char name[33] = "", desc[96] = "";
            json_str(it, "name", name, sizeof(name));
            json_str(it, "description", desc, sizeof(desc));
            char hay[160];
            snprintf(hay, sizeof(hay), "%s %s", name, desc);
            for (char *p = hay; *p; p++) {
                if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
            }
            if (strstr(hay, kw)) {
                print_entry(ctx, it);
                found++;
            }
        }
        cJSON_Delete(idx);
        shell_ctx_printf(ctx, "%d match(es)\n", found);
        return 0;
    }
    if (strcmp(sub, "info") == 0 && argc >= 3) {
        cJSON *idx = load_index();
        cJSON *it = idx ? index_find(idx, argv[2]) : NULL;
        if (!it) {
            if (idx) cJSON_Delete(idx);
            shell_ctx_puts(ctx, "not found in repo index (run 'pkg update')\n");
            return 1;
        }
        print_entry(ctx, it);
        cJSON_Delete(idx);
        return 0;
    }
    if (strcmp(sub, "install") == 0 && argc >= 3) {
        shell_ctx_printf(ctx, "installing %s ...\n", argv[2]);
        esp_err_t e = appstore_install(argv[2], err, sizeof(err));
        shell_ctx_printf(ctx, "%s\n", err);
        return e == ESP_OK ? 0 : 1;
    }
    if (strcmp(sub, "remove") == 0 && argc >= 3) {
        esp_err_t e = appstore_remove(argv[2], err, sizeof(err));
        shell_ctx_printf(ctx, "%s\n", err);
        return e == ESP_OK ? 0 : 1;
    }
    if (strcmp(sub, "upgrade") == 0) {
        int cnt = 0;
        if (appstore_upgrade_all(&cnt, err, sizeof(err)) != ESP_OK) {
            shell_ctx_puts(ctx, "upgrade failed: no repo index\n");
            return 1;
        }
        shell_ctx_printf(ctx, "upgraded %d package(s)\n", cnt);
        return 0;
    }
    if (strcmp(sub, "repo") == 0) {
        if (argc < 3) {
            char url[160] = "";
            appstore_get_repo_url(url, sizeof(url));
            shell_ctx_printf(ctx, "repo: %s\n", url[0] ? url : "(not set)");
            return 0;
        }
        if (appstore_set_repo_url(argv[2]) != ESP_OK) {
            shell_ctx_puts(ctx, "invalid url (must start with http:// or https://)\n");
            return 1;
        }
        shell_ctx_printf(ctx, "repo set: %s\n", argv[2]);
        return 0;
    }
    if (strcmp(sub, "key") == 0) {
        if (argc >= 4 && strcmp(argv[2], "set") == 0) {
            if (appstore_set_pubkey_hex(argv[3]) != ESP_OK) {
                shell_ctx_puts(ctx, "invalid hex key (need 64 hex chars)\n");
                return 1;
            }
            shell_ctx_puts(ctx, "public key saved\n");
            return 0;
        }
        if (argc >= 3 && strcmp(argv[2], "clear") == 0) {
            appstore_clear_pubkey();
            shell_ctx_puts(ctx, "public key cleared\n");
            return 0;
        }
        char hex[80] = "";
        appstore_get_pubkey_hex(hex, sizeof(hex));
        shell_ctx_printf(ctx, "ed25519 pubkey: %s\n", hex[0] ? hex : "(not set)");
        return 0;
    }
    shell_ctx_printf(ctx, "pkg: unknown subcommand '%s'\n", sub);
    return 1;
}

static const shell_cmd_t s_pkg_cmd = {
    .name = "pkg",
    .help = "package manager / app store",
    .hint = "<update|list|search|info|install|remove|upgrade|repo|key>",
    .fn = cmd_pkg,
    .min_role = SHELL_ROLE_ADMIN,
};

esp_err_t appstore_init(void)
{
    shell_register(&s_pkg_cmd);
    ESP_LOGI(TAG, "app store package manager ready");
    return ESP_OK;
}
