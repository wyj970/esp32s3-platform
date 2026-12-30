#include "wasmrt.h"

#include <dirent.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bh_platform.h"
#include "board.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "netmqtt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "shell.h"
#include "svc.h"
#include "wasm_export.h"

#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

static const char *TAG = "wasmrt";

#define APP_ROOT "/apps"
#define APP_MAX_WASM_SIZE (1024 * 1024)
#define APP_STACK_SIZE (32 * 1024)
#define APP_HEAP_SIZE (16 * 1024)

static bool s_inited;
static volatile bool s_appd_running;
static char s_current_app[33];
static volatile bool s_app_running;
static wasm_module_inst_t s_running_inst;

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static char *read_all(const char *path, size_t *out_len, size_t max_len)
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

static void *wasm_ptr(wasm_exec_env_t env, uint32_t off, uint32_t len)
{
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    if (!inst || len == 0 || !wasm_runtime_validate_app_addr(inst, off, len)) {
        return NULL;
    }
    return wasm_runtime_addr_app_to_native(inst, off);
}

/* ------------------------------------------------------------------ */
/* native host API (import module "env")                               */
/* ------------------------------------------------------------------ */

static int32_t host_log(wasm_exec_env_t env, uint32_t ptr, uint32_t len)
{
    if (len > 255) len = 255;
    char *p = (char *)wasm_ptr(env, ptr, len ? len : 1);
    if (!p) return -1;
    char buf[256];
    memcpy(buf, p, len);
    buf[len] = 0;
    ESP_LOGI("wasmapp", "%s", buf);
    return (int32_t)len;
}

static int32_t host_gpio_mode(wasm_exec_env_t env, int32_t pin, int32_t mode)
{
    (void)env;
    if (pin < 0 || pin > 48) return -1;
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    switch (mode) {
    case 0: cfg.mode = GPIO_MODE_INPUT; break;
    case 1: cfg.mode = GPIO_MODE_INPUT_OUTPUT; break;
    case 2: cfg.mode = GPIO_MODE_INPUT; cfg.pull_up_en = GPIO_PULLUP_ENABLE; break;
    case 3: cfg.mode = GPIO_MODE_INPUT; cfg.pull_down_en = GPIO_PULLDOWN_ENABLE; break;
    default: return -2;
    }
    return gpio_config(&cfg) == ESP_OK ? 0 : -3;
}

static int32_t host_gpio_set(wasm_exec_env_t env, int32_t pin, int32_t level)
{
    (void)env;
    if (pin < 0 || pin > 48) return -1;
    gpio_set_level((gpio_num_t)pin, level ? 1 : 0);
    return 0;
}

static int32_t host_gpio_get(wasm_exec_env_t env, int32_t pin)
{
    (void)env;
    if (pin < 0 || pin > 48) return -1;
    return gpio_get_level((gpio_num_t)pin);
}

static int32_t host_delay_ms(wasm_exec_env_t env, int32_t ms)
{
    (void)env;
    if (ms < 0) ms = 0;
    if (ms > 60000) ms = 60000;
    vTaskDelay(pdMS_TO_TICKS(ms));
    return 0;
}

static int32_t host_uptime_ms(wasm_exec_env_t env)
{
    (void)env;
    return (int32_t)(esp_timer_get_time() / 1000);
}

static int32_t host_http_get(wasm_exec_env_t env, uint32_t url_off, uint32_t url_len,
                             uint32_t out_off, uint32_t out_max)
{
    if (url_len == 0 || url_len > 200 || out_max == 0 || out_max > 8192) return -1;
    char *up = (char *)wasm_ptr(env, url_off, url_len);
    if (!up) return -2;
    char url[208];
    memcpy(url, up, url_len);
    url[url_len] = 0;
    char *out = (char *)wasm_ptr(env, out_off, out_max);
    if (!out) return -3;
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
        .buffer_size = 1024,
        .keep_alive_enable = false,
    };
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -10;
    if (esp_http_client_open(c, 0) != ESP_OK) {
        esp_http_client_cleanup(c);
        return -11;
    }
    esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return -12;
    }
    int total = 0;
    while (total < (int)out_max) {
        int r = esp_http_client_read(c, out + total, (int)out_max - total);
        if (r <= 0) break;
        total += r;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return total;
}

static bool kv_key_sane(const char *k, int n)
{
    if (n <= 0 || n > 40) return false;
    for (int i = 0; i < n; i++) {
        char c = k[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

static int32_t host_kv_set(wasm_exec_env_t env, uint32_t k_off, uint32_t k_len, uint32_t v_off,
                           uint32_t v_len)
{
    if (v_len > 4096) return -1;
    char *kp = (char *)wasm_ptr(env, k_off, k_len ? k_len : 1);
    char *vp = (char *)wasm_ptr(env, v_off, v_len ? v_len : 1);
    if (!kp || !vp || !kv_key_sane(kp, (int)k_len)) return -2;
    char key[44];
    memcpy(key, kp, k_len);
    key[k_len] = 0;
    char dir[80], path[320];
    snprintf(dir, sizeof(dir), APP_ROOT "/%s/.kv", s_current_app);
    mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/%s", dir, key);
    FILE *f = fopen(path, "wb");
    if (!f) return -3;
    size_t w = v_len ? fwrite(vp, 1, v_len, f) : 0;
    fclose(f);
    return w == v_len ? 0 : -4;
}

static int32_t host_kv_get(wasm_exec_env_t env, uint32_t k_off, uint32_t k_len, uint32_t out_off,
                           uint32_t out_max)
{
    if (out_max == 0 || out_max > 4096) return -1;
    char *kp = (char *)wasm_ptr(env, k_off, k_len ? k_len : 1);
    char *out = (char *)wasm_ptr(env, out_off, out_max);
    if (!kp || !out || !kv_key_sane(kp, (int)k_len)) return -2;
    char key[44], path[160];
    memcpy(key, kp, k_len);
    key[k_len] = 0;
    snprintf(path, sizeof(path), APP_ROOT "/%s/.kv/%s", s_current_app, key);
    FILE *f = fopen(path, "rb");
    if (!f) return -3;
    size_t r = fread(out, 1, out_max, f);
    fclose(f);
    return (int32_t)r;
}

static esp_err_t i2c_dev_add(uint32_t addr, i2c_master_dev_handle_t *dev)
{
    i2c_master_bus_handle_t bus;
    esp_err_t err = board_i2c_bus(&bus);
    if (err != ESP_OK) return err;
    i2c_device_config_t dcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = (uint16_t)addr,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(bus, &dcfg, dev);
}

static int32_t host_i2c_read(wasm_exec_env_t env, int32_t addr, int32_t reg, uint32_t out_off,
                             uint32_t len)
{
    if (addr < 0 || addr > 0x7f || reg < 0 || len == 0 || len > 64) return -1;
    char *out = (char *)wasm_ptr(env, out_off, len);
    if (!out) return -2;
    i2c_master_dev_handle_t dev;
    if (i2c_dev_add((uint32_t)addr, &dev) != ESP_OK) return -3;
    uint8_t regb = (uint8_t)reg;
    esp_err_t err = i2c_master_transmit_receive(dev, &regb, 1, (uint8_t *)out, len, 200);
    i2c_master_bus_rm_device(dev);
    return err == ESP_OK ? (int32_t)len : -4;
}

static int32_t host_i2c_write(wasm_exec_env_t env, int32_t addr, int32_t reg, uint32_t ptr,
                              uint32_t len)
{
    if (addr < 0 || addr > 0x7f || reg < 0 || len > 64) return -1;
    char *p = (char *)wasm_ptr(env, ptr, len ? len : 1);
    if (!p) return -2;
    uint8_t buf[65];
    buf[0] = (uint8_t)reg;
    if (len) memcpy(buf + 1, p, len);
    i2c_master_dev_handle_t dev;
    if (i2c_dev_add((uint32_t)addr, &dev) != ESP_OK) return -3;
    esp_err_t err = i2c_master_transmit(dev, buf, len + 1, 200);
    i2c_master_bus_rm_device(dev);
    return err == ESP_OK ? 0 : -4;
}

static int32_t host_mqtt_publish(wasm_exec_env_t env, uint32_t t_off, uint32_t t_len,
                                 uint32_t d_off, uint32_t d_len)
{
    if (t_len == 0 || t_len > 100 || d_len > 512) return -1;
    char *tp = (char *)wasm_ptr(env, t_off, t_len);
    char *dp = (char *)wasm_ptr(env, d_off, d_len ? d_len : 1);
    if (!tp || !dp) return -2;
    char topic[104];
    memcpy(topic, tp, t_len);
    topic[t_len] = 0;
    int id = netmqtt_publish(topic, dp, (int)d_len);
    return id >= 0 ? 0 : -3;
}

static NativeSymbol s_native_symbols[] = {
    {"host_log", host_log, "(ii)i", NULL},
    {"host_gpio_mode", host_gpio_mode, "(ii)i", NULL},
    {"host_gpio_set", host_gpio_set, "(ii)i", NULL},
    {"host_gpio_get", host_gpio_get, "(i)i", NULL},
    {"host_delay_ms", host_delay_ms, "(i)i", NULL},
    {"host_uptime_ms", host_uptime_ms, "()i", NULL},
    {"host_http_get", host_http_get, "(iiii)i", NULL},
    {"host_kv_set", host_kv_set, "(iiii)i", NULL},
    {"host_kv_get", host_kv_get, "(iiii)i", NULL},
    {"host_i2c_read", host_i2c_read, "(iiii)i", NULL},
    {"host_i2c_write", host_i2c_write, "(iiii)i", NULL},
    {"host_mqtt_publish", host_mqtt_publish, "(iiii)i", NULL},
};

/* ------------------------------------------------------------------ */
/* app runner                                                          */
/* ------------------------------------------------------------------ */

static void *app_task(void *arg)
{
    char name[33];
    strlcpy(name, (char *)arg, sizeof(name));
    free(arg);
    char path[320];
    char errbuf[128] = "";
    snprintf(path, sizeof(path), APP_ROOT "/%s/manifest.json", name);
    size_t mlen = 0;
    char *mtxt = read_all(path, &mlen, 4096);
    if (!mtxt) {
        ESP_LOGE(TAG, "app '%s': manifest not found", name);
        goto out;
    }
    cJSON *root = cJSON_ParseWithLength(mtxt, mlen);
    free(mtxt);
    if (!root) {
        ESP_LOGE(TAG, "app '%s': invalid manifest json", name);
        goto out;
    }
    char entry[64] = "";
    cJSON *e = cJSON_GetObjectItemCaseSensitive(root, "entry");
    if (cJSON_IsString(e) && e->valuestring) strlcpy(entry, e->valuestring, sizeof(entry));
    cJSON_Delete(root);
    if (!entry[0]) {
        ESP_LOGE(TAG, "app '%s': manifest has no entry (wasm file)", name);
        goto out;
    }
    snprintf(path, sizeof(path), APP_ROOT "/%s/%s", name, entry);
    size_t wlen = 0;
    uint8_t *wasm_buf = (uint8_t *)read_all(path, &wlen, APP_MAX_WASM_SIZE);
    if (!wasm_buf) {
        ESP_LOGE(TAG, "app '%s': cannot read wasm '%s'", name, entry);
        goto out;
    }
    strlcpy(s_current_app, name, sizeof(s_current_app));
    wasm_module_t module =
        wasm_runtime_load(wasm_buf, (uint32_t)wlen, errbuf, sizeof(errbuf));
    if (!module) {
        ESP_LOGE(TAG, "app '%s': load failed: %s", name, errbuf);
        free(wasm_buf);
        s_current_app[0] = 0;
        goto out;
    }
#if WASM_ENABLE_LIBC_WASI != 0
    /* preopen the app's own directory as guest "/" for WASI libc apps */
    {
        /* preopen the app's own host directory with the same guest path */
        char hostdir[96];
        snprintf(hostdir, sizeof(hostdir), APP_ROOT "/%s", name);
        const char *dir_list[] = {hostdir};
        char *wasi_argv[] = {entry};
        wasm_runtime_set_wasi_args(module, dir_list, 1, NULL, 0, NULL, 0, wasi_argv, 1);
    }
#endif
    wasm_module_inst_t inst =
        wasm_runtime_instantiate(module, APP_STACK_SIZE, APP_HEAP_SIZE, errbuf, sizeof(errbuf));
    if (!inst) {
        ESP_LOGE(TAG, "app '%s': instantiate failed: %s", name, errbuf);
        wasm_runtime_unload(module);
        free(wasm_buf);
        s_current_app[0] = 0;
        goto out;
    }
    wasm_exec_env_t env = wasm_runtime_create_exec_env(inst, APP_STACK_SIZE);
    const char *entry_names[] = {"app_main", "_start", "main"};
    wasm_function_inst_t fn = NULL;
    for (size_t i = 0; i < 3 && !fn; i++) {
        fn = wasm_runtime_lookup_function(inst, entry_names[i]);
    }
    if (fn && env) {
        s_running_inst = inst;
        s_app_running = true;
        ESP_LOGI(TAG, "app '%s' started", name);
        uint32_t argv[2] = {0, 0};
        bool ok = wasm_runtime_call_wasm(env, fn, 0, argv);
        const char *ex = wasm_runtime_get_exception(inst);
        if (!ok || ex) {
            ESP_LOGE(TAG, "app '%s' exception: %s", name, ex ? ex : "unknown");
        } else {
            ESP_LOGI(TAG, "app '%s' finished (ret=%d)", name, (int32_t)argv[0]);
        }
        s_app_running = false;
        s_running_inst = NULL;
    } else {
        ESP_LOGE(TAG, "app '%s': no entry function (app_main/_start/main)", name);
    }
    if (env) wasm_runtime_destroy_exec_env(env);
    wasm_runtime_deinstantiate(inst);
    wasm_runtime_unload(module);
    free(wasm_buf);
    s_current_app[0] = 0;
out:
    s_app_running = false;
    s_running_inst = NULL;
    return NULL;
}

static esp_err_t run_app(const char *name, char *err, size_t errlen)
{
    if (!name || !name[0] || strchr(name, '/') || strchr(name, '.') || strlen(name) > 32) {
        snprintf(err, errlen, "invalid app name");
        return ESP_ERR_INVALID_ARG;
    }
    if (s_app_running) {
        snprintf(err, errlen, "another app is running: %s", s_current_app);
        return ESP_ERR_INVALID_STATE;
    }
    char path[320];
    snprintf(path, sizeof(path), APP_ROOT "/%s/manifest.json", name);
    struct stat st;
    if (stat(path, &st) != 0) {
        snprintf(err, errlen, "app '%s' is not installed", name);
        return ESP_ERR_NOT_FOUND;
    }
    char *arg = strdup(name);
    if (!arg) {
        snprintf(err, errlen, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 24576);
    int pr = pthread_create(&th, &attr, app_task, arg);
    pthread_attr_destroy(&attr);
    if (pr != 0) {
        free(arg);
        snprintf(err, errlen, "cannot create app thread (%d)", pr);
        return ESP_ERR_NO_MEM;
    }
    snprintf(err, errlen, "started app '%s'", name);
    return ESP_OK;
}

static void stop_app(void)
{
    if (s_app_running && s_running_inst) {
        wasm_runtime_terminate(s_running_inst);
        for (int i = 0; i < 40 && s_app_running; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}

/* ------------------------------------------------------------------ */
/* service + command                                                   */
/* ------------------------------------------------------------------ */

static esp_err_t appd_start(void)
{
    if (!s_inited) {
        return ESP_FAIL;
    }
    /* autostart first installed app with autostart=true and a wasm entry */
    DIR *d = opendir(APP_ROOT);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            char path[320];
            snprintf(path, sizeof(path), APP_ROOT "/%s/manifest.json", e->d_name);
            size_t len = 0;
            char *txt = read_all(path, &len, 4096);
            if (!txt) continue;
            cJSON *root = cJSON_ParseWithLength(txt, len);
            free(txt);
            if (!root) continue;
            bool autostart = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "autostart"));
            cJSON *en = cJSON_GetObjectItemCaseSensitive(root, "entry");
            char entry[48] = "";
            if (cJSON_IsString(en) && en->valuestring) strlcpy(entry, en->valuestring, sizeof(entry));
            cJSON_Delete(root);
            if (autostart && entry[0]) {
                char err[96];
                if (run_app(e->d_name, err, sizeof(err)) == ESP_OK) {
                    ESP_LOGI(TAG, "autostart: %s", err);
                    break;
                }
            }
        }
        closedir(d);
    }
    s_appd_running = true;
    return ESP_OK;
}

static esp_err_t appd_stop(void)
{
    stop_app();
    s_appd_running = false;
    return ESP_OK;
}

static bool appd_running(void)
{
    return s_appd_running;
}

static int cmd_app(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: app run <name> | stop | list | status\n");
        return 1;
    }
    if (strcmp(argv[1], "run") == 0 && argc >= 3) {
        if (ctx->role < SHELL_ROLE_ADMIN) {
            shell_ctx_puts(ctx, "app run: permission denied (admin only)\n");
            return 1;
        }
        char err[96] = "";
        esp_err_t e = run_app(argv[2], err, sizeof(err));
        shell_ctx_printf(ctx, "%s\n", err);
        return e == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "stop") == 0) {
        if (ctx->role < SHELL_ROLE_ADMIN) {
            shell_ctx_puts(ctx, "app stop: permission denied (admin only)\n");
            return 1;
        }
        if (!s_app_running) {
            shell_ctx_puts(ctx, "no app is running\n");
            return 0;
        }
        stop_app();
        shell_ctx_puts(ctx, "app stopped\n");
        return 0;
    }
    if (strcmp(argv[1], "status") == 0) {
        shell_ctx_printf(ctx, "wasm runtime: %s, appd: %s\n", s_inited ? "ready" : "not initialized",
                         svc_is_running("appd") ? "running" : "stopped");
        shell_ctx_printf(ctx, "running app: %s\n", s_app_running ? s_current_app : "(none)");
        return 0;
    }
    if (strcmp(argv[1], "list") == 0) {
        DIR *d = opendir(APP_ROOT);
        if (!d) {
            shell_ctx_puts(ctx, "cannot open /apps\n");
            return 1;
        }
        struct dirent *e;
        int n = 0;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            char path[320];
            snprintf(path, sizeof(path), APP_ROOT "/%s/manifest.json", e->d_name);
            size_t len = 0;
            char *txt = read_all(path, &len, 4096);
            if (!txt) continue;
            cJSON *root = cJSON_ParseWithLength(txt, len);
            free(txt);
            if (!root) continue;
            cJSON *en = cJSON_GetObjectItemCaseSensitive(root, "entry");
            cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "version");
            const char *entry = (cJSON_IsString(en) && en->valuestring) ? en->valuestring : "-";
            const char *version = (cJSON_IsString(ver) && ver->valuestring) ? ver->valuestring : "?";
            bool autostart = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "autostart"));
            shell_ctx_printf(ctx, "%-16s %-8s entry=%-12s autostart=%s%s\n", e->d_name, version, entry,
                             autostart ? "yes" : "no",
                             (s_app_running && strcmp(s_current_app, e->d_name) == 0) ? " RUNNING" : "");
            cJSON_Delete(root);
            n++;
        }
        closedir(d);
        if (!n) shell_ctx_puts(ctx, "no apps installed\n");
        return 0;
    }
    shell_ctx_printf(ctx, "app: unknown subcommand '%s'\n", argv[1]);
    return 1;
}

static const shell_cmd_t s_app_cmd = {
    .name = "app",
    .help = "WASM app runtime (run/stop/list/status)",
    .hint = "<run|stop|list|status>",
    .fn = cmd_app,
};

esp_err_t wasmrt_init(void)
{
    if (!s_inited) {
        RuntimeInitArgs init_args;
        memset(&init_args, 0, sizeof(init_args));
        init_args.mem_alloc_type = Alloc_With_Allocator;
        init_args.mem_alloc_option.allocator.malloc_func = (void *)os_malloc;
        init_args.mem_alloc_option.allocator.realloc_func = (void *)os_realloc;
        init_args.mem_alloc_option.allocator.free_func = (void *)os_free;
        init_args.native_module_name = "env";
        init_args.native_symbols = s_native_symbols;
        init_args.n_native_symbols = sizeof(s_native_symbols) / sizeof(s_native_symbols[0]);
        if (!wasm_runtime_full_init(&init_args)) {
            ESP_LOGE(TAG, "wasm_runtime_full_init failed");
            return ESP_FAIL;
        }
        wasm_runtime_set_log_level(WASM_LOG_LEVEL_ERROR);
        s_inited = true;
        ESP_LOGI(TAG, "WAMR initialized (interp=%d fast=%d aot=%d wasi=%d)",
                 WASM_ENABLE_INTERP, WASM_ENABLE_FAST_INTERP, WASM_ENABLE_AOT, WASM_ENABLE_LIBC_WASI);
    }
    static bool registered;
    if (!registered) {
        registered = true;
        shell_register(&s_app_cmd);
        static const svc_desc_t d = {
            .name = "appd",
            .desc = "WASM app runtime (WAMR)",
            .start = appd_start,
            .stop = appd_stop,
            .is_running = appd_running,
            .default_enabled = true,
            .order = 50,
        };
        svc_register(&d);
    }
    return ESP_OK;
}
