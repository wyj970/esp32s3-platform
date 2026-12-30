#include "commands.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "auth.h"
#include "board.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_idf_version.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_freertos_hooks.h"
#include "logring.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "otamgr.h"
#include "ping/ping_sock.h"
#include "shell.h"
#include "ssh_server.h"
#include "svc.h"
#include "wifi_manager.h"

#define PLATFORM_VERSION "0.1.0"
#define I2C_SDA_PIN 41
#define I2C_SCL_PIN 42

static const char *TAG = "cmd";
static void human_size(uint64_t sz, char *out, size_t cap);
static int remove_tree(const char *path);
static char *load_input(shell_ctx_t *ctx, const char *patharg, size_t *out_len);
static int s_log_level = ESP_LOG_INFO;

static bool require_admin(shell_ctx_t *ctx, const char *what)
{
    if (ctx->role >= SHELL_ROLE_ADMIN) {
        return true;
    }
    shell_ctx_printf(ctx, "%s: permission denied (admin only)\n", what);
    return false;
}

/* ------------------------------------------------------------------ */
/* system                                                              */
/* ------------------------------------------------------------------ */

static int cmd_help(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_ctx_printf(ctx, "Commands (%d):\n", shell_count());
    for (int i = 0; i < shell_count(); i++) {
        const shell_cmd_t *c = shell_get(i);
        shell_ctx_printf(ctx, "  %-9s %-26s %s\n", c->name, c->hint ? c->hint : "",
                         c->help ? c->help : "");
    }
    return 0;
}

static int cmd_version(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    shell_ctx_printf(ctx, "esp32s3-platform v%s\n", PLATFORM_VERSION);
    shell_ctx_printf(ctx, "ESP-IDF %s\n", esp_get_idf_version());
    shell_ctx_printf(ctx, "chip: ESP32-S3 rev v%d.%d, %d cores, features=0x%lx\n", ci.revision / 100,
                     ci.revision % 100, ci.cores, (unsigned long)ci.features);
    shell_ctx_printf(ctx, "MAC: %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3],
                     mac[4], mac[5]);
    return 0;
}

static int cmd_free(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t int_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    size_t int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    shell_ctx_printf(ctx, "heap total free: %u bytes (min ever: %u)\n",
                     (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size());
    shell_ctx_printf(ctx, "internal: free=%u largest=%u min=%u\n", (unsigned)int_free,
                     (unsigned)int_largest, (unsigned)int_min);
    shell_ctx_printf(ctx, "psram: free=%u total=%u\n", (unsigned)psram_free, (unsigned)psram_total);
    return 0;
}

static const char *task_state_str(eTaskState s)
{
    switch (s) {
    case eRunning: return "RUN";
    case eReady: return "READY";
    case eBlocked: return "BLK";
    case eSuspended: return "SUSP";
    case eDeleted: return "DEL";
    default: return "?";
    }
}

/* ------------------------------------------------------------------ */
/* system monitor stats (for FinalShell/htop-style tools)              */
/* ------------------------------------------------------------------ */

static volatile uint64_t s_mon_idle_us;
static int64_t s_mon_start_us;
static int64_t s_mon_last_idle_us[2];
static bool s_mon_hooks_done;

static bool IRAM_ATTR mon_idle_hook(void)
{
    int core = xPortGetCoreID() & 1;
    int64_t now = esp_timer_get_time();
    int64_t d = now - s_mon_last_idle_us[core];
    /* While the core is idle this hook is called rapidly; a long gap means the
     * core was busy (or preempted), so only small deltas count as idle time. */
    if (d > 0 && d < 1000) {
        __atomic_add_fetch(&s_mon_idle_us, (uint64_t)d, __ATOMIC_RELAXED);
    }
    s_mon_last_idle_us[core] = now;
    return false;
}

static void monitor_cpu_jiffies(uint64_t *total, uint64_t *idle, uint64_t *busy);
static float monitor_load(void);

void system_monitor_cpu(float *busy_pct, float *load)
{
    uint64_t total = 0, idle = 0, busy = 0;
    monitor_cpu_jiffies(&total, &idle, &busy);
    if (busy_pct) *busy_pct = total ? (float)((double)busy / (double)total) * 100.0f : 0.0f;
    if (load) *load = monitor_load();
}

static void monitor_init_hooks(void)
{
    if (s_mon_hooks_done) {
        return;
    }
    s_mon_hooks_done = true;
    s_mon_start_us = esp_timer_get_time();
    esp_register_freertos_idle_hook_for_cpu(mon_idle_hook, 0);
    esp_register_freertos_idle_hook_for_cpu(mon_idle_hook, 1);
}

static void monitor_cpu_jiffies(uint64_t *total, uint64_t *idle, uint64_t *busy)
{
    int64_t dt = esp_timer_get_time() - s_mon_start_us;
    if (dt < 0) {
        dt = 0;
    }
    /* two cores, 100Hz jiffies, idle time measured in microseconds */
    uint64_t total_us = (uint64_t)dt * 2;
    uint64_t idle_us = __atomic_load_n(&s_mon_idle_us, __ATOMIC_RELAXED);
    if (idle_us > total_us) {
        idle_us = total_us;
    }
    uint64_t t = total_us / 10000;
    uint64_t id = idle_us / 10000;
    if (id > t) {
        id = t;
    }
    *total = t;
    *idle = id;
    *busy = t - id;
}

static float monitor_load(void)
{
    uint64_t t, i, b;
    monitor_cpu_jiffies(&t, &i, &b);
    if (t == 0) {
        return 0.0f;
    }
    return (float)((double)b / (double)t) * 2.0f;
}

static void monitor_mem_kb(uint64_t *total_kb, uint64_t *used_kb, uint64_t *free_kb)
{
    size_t total = heap_caps_get_total_size(MALLOC_CAP_DEFAULT);
    size_t avail = esp_get_free_heap_size();
    if (total < avail) {
        total = avail;
    }
    *total_kb = total / 1024;
    *free_kb = avail / 1024;
    *used_kb = (total - avail) / 1024;
}

static int cmd_ps(shell_ctx_t *ctx, int argc, char **argv)
{
    bool procs_mode = false;
    for (int i = 1; i < argc; i++) {
        if (strstr(argv[i], "HewO") || strstr(argv[i], "lstart") || strstr(argv[i], "aux") ||
            strstr(argv[i], "ef") || strstr(argv[i], " ax") || strcmp(argv[i], "ex") == 0) {
            procs_mode = true;
        }
    }
    static TaskStatus_t tasks[32];
    UBaseType_t n = uxTaskGetSystemState(tasks, 32, NULL);
    if (procs_mode) {
        /* Linux-style `ps -HewO lstart ex` output (parsed by FinalShell) */
        time_t boot = time(NULL) - (time_t)(esp_timer_get_time() / 1000000);
        struct tm btm;
        localtime_r(&boot, &btm);
        char started[32];
        strftime(started, sizeof(started), "%a %b %e %H:%M:%S %Y", &btm);
        shell_ctx_puts(ctx, "    PID                  STARTED S TTY          TIME COMMAND\n");
        for (UBaseType_t i = 0; i < n; i++) {
            shell_ctx_printf(ctx, "%-7u %-24s S ?        00:00:00 %s\n", (unsigned)tasks[i].xTaskNumber,
                             started, tasks[i].pcTaskName);
        }
        return 0;
    }
    shell_ctx_printf(ctx, "%-16s %-6s %-4s %-10s %s\n", "NAME", "STATE", "PRIO", "STACK_FREE", "NUM");
    for (UBaseType_t i = 0; i < n; i++) {
        shell_ctx_printf(ctx, "%-16s %-6s %-4u %-10u %u\n", tasks[i].pcTaskName,
                         task_state_str(tasks[i].eCurrentState), (unsigned)tasks[i].uxCurrentPriority,
                         (unsigned)tasks[i].usStackHighWaterMark, (unsigned)tasks[i].xTaskNumber);
    }
    return 0;
}

static int cmd_free_linux(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    uint64_t tk, uk, fk;
    monitor_mem_kb(&tk, &uk, &fk);
    shell_ctx_puts(ctx,
                   "               total        used        free      shared  buff/cache   available\n");
    shell_ctx_printf(ctx, "Mem:     %11llu %11llu %11llu %11d %11d %11llu\n", (unsigned long long)tk,
                     (unsigned long long)uk, (unsigned long long)fk, 0, 0, (unsigned long long)fk);
    shell_ctx_puts(ctx, "Swap:              0           0           0\n");
    return 0;
}

static int cmd_reboot(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_ctx_puts(ctx, "rebooting...\n");
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
    return 0;
}

static int cmd_uptime(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    int64_t sec = esp_timer_get_time() / 1000000;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    float load = monitor_load();
    char upstr[64];
    int days = (int)(sec / 86400);
    int hh = (int)((sec % 86400) / 3600);
    int mm = (int)((sec % 3600) / 60);
    if (days > 0) {
        snprintf(upstr, sizeof(upstr), "%d day%s, %2d:%02d", days, days == 1 ? "" : "s", hh, mm);
    } else {
        snprintf(upstr, sizeof(upstr), "%2d:%02d", hh, mm);
    }
    shell_ctx_printf(ctx, " %02d:%02d:%02d up %s,  1 user,  load average: %.2f, %.2f, %.2f\n",
                     tm.tm_hour, tm.tm_min, tm.tm_sec, upstr, load, load, load);
    return 0;
}

static int cmd_loglevel(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc > 1) {
        long lv;
        if (shell_parse_int(argv[1], &lv) == 0 && lv >= 0 && lv <= 5) {
            s_log_level = (int)lv;
            esp_log_level_set("*", (esp_log_level_t)lv);
        } else {
            shell_ctx_puts(ctx, "usage: loglevel <0=none 1=error 2=warn 3=info 4=debug 5=verbose>\n");
            return 1;
        }
    }
    shell_ctx_printf(ctx, "log level: %d\n", s_log_level);
    return 0;
}

static int cmd_dmesg(shell_ctx_t *ctx, int argc, char **argv)
{
    bool clear = (argc > 1 && strcmp(argv[1], "-c") == 0);
    char *buf = (char *)malloc(8192);
    if (!buf) {
        shell_ctx_puts(ctx, "out of memory\n");
        return 1;
    }
    int n = logring_read(buf, 8192);
    if (n > 0 && ctx->write) {
        ctx->write(ctx, buf, (size_t)n);
        if (buf[n - 1] != '\n') ctx->write(ctx, "\n", 1);
    } else {
        shell_ctx_puts(ctx, "(log buffer empty)\n");
    }
    free(buf);
    if (clear) logring_clear();
    return 0;
}

static int cmd_time(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc > 1) {
        char cmd[512] = "";
        for (int i = 1; i < argc; i++) {
            if (i > 1) strlcat(cmd, " ", sizeof(cmd));
            strlcat(cmd, argv[i], sizeof(cmd));
        }
        int64_t t0 = esp_timer_get_time();
        int rc = shell_exec_line(ctx, cmd);
        int64_t dt = esp_timer_get_time() - t0;
        shell_ctx_printf(ctx, "real\t%llu.%03llus\n", (unsigned long long)(dt / 1000000),
                         (unsigned long long)((dt % 1000000) / 1000));
        return rc;
    }
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char buf[64];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &tm);
    sntp_sync_status_t st = sntp_get_sync_status();
    shell_ctx_printf(ctx, "time: %s (epoch %lld)\n", buf, (long long)now);
    shell_ctx_printf(ctx, "sntp sync status: %s\n",
                     st == SNTP_SYNC_STATUS_COMPLETED
                         ? "completed"
                         : (st == SNTP_SYNC_STATUS_IN_PROGRESS ? "in-progress" : "not-synced"));
    return 0;
}

/* ------------------------------------------------------------------ */
/* wifi / ping                                                         */
/* ------------------------------------------------------------------ */

static int cmd_wifi(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: wifi status|scan|connect <ssid> [pass]|disconnect|forget|ap <on|off>\n");
        return 1;
    }
    if (strcmp(argv[1], "status") != 0 && strcmp(argv[1], "scan") != 0 && !require_admin(ctx, "wifi")) {
        return 1;
    }
    if (strcmp(argv[1], "status") == 0) {
        char ip[16] = "", ssid[33] = "", apssid[33] = "";
        netcfg_get_ip(ip, sizeof(ip));
        netcfg_get_sta_ssid(ssid, sizeof(ssid));
        netcfg_get_ap_ssid(apssid, sizeof(apssid));
        shell_ctx_printf(ctx, "status: %s\n", netcfg_status_str());
        shell_ctx_printf(ctx, "service running: %s\n", svc_is_running("wifi") ? "yes" : "no");
        shell_ctx_printf(ctx, "station ssid: %s\n", ssid[0] ? ssid : "-");
        shell_ctx_printf(ctx, "station ip:   %s\n", ip[0] ? ip : "-");
        shell_ctx_printf(ctx, "rssi:         %d dBm\n", netcfg_get_rssi());
        shell_ctx_printf(ctx, "provisioning AP: %s%s\n", netcfg_ap_active() ? "on " : "off",
                         netcfg_ap_active() ? apssid : "");
        return 0;
    }
    if (strcmp(argv[1], "scan") == 0) {
        static char out[1536];
        esp_err_t err = netcfg_scan(out, sizeof(out));
        if (err != ESP_OK) {
            shell_ctx_printf(ctx, "scan failed: %s\n", esp_err_to_name(err));
            return 1;
        }
        shell_ctx_puts(ctx, out);
        return 0;
    }
    if (strcmp(argv[1], "connect") == 0) {
        if (argc < 3) {
            shell_ctx_puts(ctx, "usage: wifi connect <ssid> [password]\n");
            return 1;
        }
        const char *pass = argc > 3 ? argv[3] : "";
        esp_err_t err = netcfg_connect(argv[2], pass, true);
        if (err != ESP_OK) {
            shell_ctx_printf(ctx, "connect failed: %s\n", esp_err_to_name(err));
            return 1;
        }
        shell_ctx_printf(ctx, "connecting to '%s' (credentials saved)\n", argv[2]);
        return 0;
    }
    if (strcmp(argv[1], "disconnect") == 0) {
        netcfg_disconnect();
        shell_ctx_puts(ctx, "disconnected\n");
        return 0;
    }
    if (strcmp(argv[1], "forget") == 0) {
        netcfg_forget();
        shell_ctx_puts(ctx, "saved credentials erased\n");
        return 0;
    }
    if (strcmp(argv[1], "ap") == 0) {
        if (argc < 3 || (strcmp(argv[2], "on") != 0 && strcmp(argv[2], "off") != 0)) {
            shell_ctx_puts(ctx, "usage: wifi ap <on|off>\n");
            return 1;
        }
        netcfg_set_ap(strcmp(argv[2], "on") == 0);
        shell_ctx_printf(ctx, "AP %s\n", argv[2]);
        return 0;
    }
    shell_ctx_printf(ctx, "wifi: unknown subcommand '%s'\n", argv[1]);
    return 1;
}

typedef struct {
    SemaphoreHandle_t done;
    volatile uint32_t recv;
    volatile uint32_t timeout;
} ping_result_t;

static void ping_on_success(esp_ping_handle_t hdl, void *args)
{
    ping_result_t *r = (ping_result_t *)args;
    r->recv++;
    (void)hdl;
}

static void ping_on_timeout(esp_ping_handle_t hdl, void *args)
{
    ping_result_t *r = (ping_result_t *)args;
    r->timeout++;
    (void)hdl;
}

static void ping_on_end(esp_ping_handle_t hdl, void *args)
{
    ping_result_t *r = (ping_result_t *)args;
    xSemaphoreGive(r->done);
    (void)hdl;
}

static int cmd_ping(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: ping <host> [count]\n");
        return 1;
    }
    if (!netcfg_is_connected()) {
        shell_ctx_puts(ctx, "error: wifi not connected\n");
        return 1;
    }
    int count = argc > 2 ? atoi(argv[2]) : 4;
    if (count <= 0 || count > 20) {
        count = 4;
    }
    struct addrinfo hints = {0};
    hints.ai_family = AF_INET;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(argv[1], NULL, &hints, &res);
    if (gai != 0 || !res) {
        shell_ctx_printf(ctx, "cannot resolve '%s'\n", argv[1]);
        return 1;
    }
    ip_addr_t target = {0};
    target.type = IPADDR_TYPE_V4;
    target.u_addr.ip4.addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);

    ping_result_t result = {0};
    result.done = xSemaphoreCreateBinary();
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count = (uint32_t)count;
    cfg.interval_ms = 500;
    cfg.timeout_ms = 1000;
    cfg.target_addr = target;
    esp_ping_callbacks_t cbs = {
        .cb_args = &result,
        .on_ping_success = ping_on_success,
        .on_ping_timeout = ping_on_timeout,
        .on_ping_end = ping_on_end,
    };
    esp_ping_handle_t hdl = NULL;
    esp_err_t err = esp_ping_new_session(&cfg, &cbs, &hdl);
    if (err != ESP_OK) {
        vSemaphoreDelete(result.done);
        shell_ctx_printf(ctx, "ping init failed: %s\n", esp_err_to_name(err));
        return 1;
    }
    esp_ping_start(hdl);
    TickType_t wait = pdMS_TO_TICKS(count * 600 + 4000);
    bool finished = xSemaphoreTake(result.done, wait) == pdTRUE;
    esp_ping_stop(hdl);
    esp_ping_delete_session(hdl);
    vSemaphoreDelete(result.done);
    shell_ctx_printf(ctx, "ping %s: %d sent, %u received, %u lost%s\n", argv[1], count,
                     (unsigned)result.recv, (unsigned)result.timeout, finished ? "" : " (timeout)");
    return result.recv ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* hardware                                                            */
/* ------------------------------------------------------------------ */

static int cmd_gpio(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 3) {
        shell_ctx_puts(ctx, "usage: gpio get <pin> | set <pin> <0|1> | mode <pin> <in|out|pullup|pulldown>\n");
        return 1;
    }
    long pin;
    if (shell_parse_int(argv[2], &pin) != 0 || pin < 0 || pin > 48) {
        shell_ctx_puts(ctx, "invalid pin (0-48)\n");
        return 1;
    }
    if (strcmp(argv[1], "set") == 0 || strcmp(argv[1], "mode") == 0) {
        if (!require_admin(ctx, "gpio")) {
            return 1;
        }
    }
    if (strcmp(argv[1], "get") == 0) {
        shell_ctx_printf(ctx, "gpio %ld = %d\n", pin, gpio_get_level((gpio_num_t)pin));
        return 0;
    }
    if (strcmp(argv[1], "set") == 0) {
        if (argc < 4) {
            shell_ctx_puts(ctx, "usage: gpio set <pin> <0|1>\n");
            return 1;
        }
        long val;
        if (shell_parse_int(argv[3], &val) != 0 || (val != 0 && val != 1)) {
            shell_ctx_puts(ctx, "value must be 0 or 1\n");
            return 1;
        }
        gpio_set_level((gpio_num_t)pin, (int)val);
        shell_ctx_printf(ctx, "gpio %ld <- %ld\n", pin, val);
        return 0;
    }
    if (strcmp(argv[1], "mode") == 0) {
        if (argc < 4) {
            shell_ctx_puts(ctx, "usage: gpio mode <pin> <in|out|pullup|pulldown>\n");
            return 1;
        }
        gpio_config_t cfg = {
            .pin_bit_mask = 1ULL << (int)pin,
            .mode = GPIO_MODE_DISABLE,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        if (strcmp(argv[3], "in") == 0) {
            cfg.mode = GPIO_MODE_INPUT;
        } else if (strcmp(argv[3], "out") == 0) {
            cfg.mode = GPIO_MODE_INPUT_OUTPUT;
        } else if (strcmp(argv[3], "pullup") == 0) {
            cfg.mode = GPIO_MODE_INPUT;
            cfg.pull_up_en = GPIO_PULLUP_ENABLE;
        } else if (strcmp(argv[3], "pulldown") == 0) {
            cfg.mode = GPIO_MODE_INPUT;
            cfg.pull_down_en = GPIO_PULLDOWN_ENABLE;
        } else {
            shell_ctx_puts(ctx, "mode must be in|out|pullup|pulldown\n");
            return 1;
        }
        esp_err_t err = gpio_config(&cfg);
        if (err != ESP_OK) {
            shell_ctx_printf(ctx, "gpio_config failed: %s\n", esp_err_to_name(err));
            return 1;
        }
        shell_ctx_printf(ctx, "gpio %ld mode=%s\n", pin, argv[3]);
        return 0;
    }
    shell_ctx_printf(ctx, "gpio: unknown subcommand '%s'\n", argv[1]);
    return 1;
}

static i2c_master_bus_handle_t s_i2c_bus;

static esp_err_t i2c_ensure_bus(void)
{
    return board_i2c_bus(&s_i2c_bus);
}

static esp_err_t i2c_add_dev(uint32_t addr, i2c_master_dev_handle_t *dev)
{
    i2c_device_config_t dcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = (uint16_t)addr,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(s_i2c_bus, &dcfg, dev);
}

static int cmd_i2c(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: i2c scan | read <addr> <reg> [len] | write <addr> <reg> <bytes...>\n");
        return 1;
    }
    if (strcmp(argv[1], "write") == 0 && !require_admin(ctx, "i2c")) {
        return 1;
    }
    esp_err_t err = i2c_ensure_bus();
    if (err != ESP_OK) {
        shell_ctx_printf(ctx, "i2c bus init failed: %s\n", esp_err_to_name(err));
        return 1;
    }
    if (strcmp(argv[1], "scan") == 0) {
        shell_ctx_printf(ctx, "scanning I2C bus (SDA=%d SCL=%d)...\n", I2C_SDA_PIN, I2C_SCL_PIN);
        int found = 0;
        for (int addr = 0x08; addr <= 0x77; addr++) {
            if (i2c_master_probe(s_i2c_bus, (uint16_t)addr, 30) == ESP_OK) {
                shell_ctx_printf(ctx, "  found device at 0x%02X\n", addr);
                found++;
            }
        }
        shell_ctx_printf(ctx, "%d device(s) found\n", found);
        return 0;
    }
    if (strcmp(argv[1], "read") == 0) {
        if (argc < 4) {
            shell_ctx_puts(ctx, "usage: i2c read <addr> <reg> [len]\n");
            return 1;
        }
        long addr, reg, len = 1;
        if (shell_parse_int(argv[2], &addr) != 0 || shell_parse_int(argv[3], &reg) != 0 ||
            (argc > 4 && shell_parse_int(argv[4], &len) != 0) || len < 1 || len > 64) {
            shell_ctx_puts(ctx, "invalid arguments\n");
            return 1;
        }
        i2c_master_dev_handle_t dev;
        if (i2c_add_dev((uint32_t)addr, &dev) != ESP_OK) {
            shell_ctx_puts(ctx, "add device failed\n");
            return 1;
        }
        uint8_t regb = (uint8_t)reg;
        uint8_t data[64];
        err = i2c_master_transmit_receive(dev, &regb, 1, data, (size_t)len, 200);
        i2c_master_bus_rm_device(dev);
        if (err != ESP_OK) {
            shell_ctx_printf(ctx, "read failed: %s\n", esp_err_to_name(err));
            return 1;
        }
        shell_ctx_printf(ctx, "0x%02lX:", addr);
        for (long i = 0; i < len; i++) {
            shell_ctx_printf(ctx, " %02X", data[i]);
        }
        shell_ctx_puts(ctx, "\n");
        return 0;
    }
    if (strcmp(argv[1], "write") == 0) {
        if (argc < 5) {
            shell_ctx_puts(ctx, "usage: i2c write <addr> <reg> <bytes...>\n");
            return 1;
        }
        long addr, reg;
        if (shell_parse_int(argv[2], &addr) != 0 || shell_parse_int(argv[3], &reg) != 0) {
            shell_ctx_puts(ctx, "invalid addr/reg\n");
            return 1;
        }
        uint8_t buf[65];
        size_t n = 0;
        buf[n++] = (uint8_t)reg;
        for (int i = 4; i < argc && n < sizeof(buf); i++) {
            long v;
            if (shell_parse_int(argv[i], &v) != 0) {
                shell_ctx_puts(ctx, "invalid byte\n");
                return 1;
            }
            buf[n++] = (uint8_t)v;
        }
        i2c_master_dev_handle_t dev;
        if (i2c_add_dev((uint32_t)addr, &dev) != ESP_OK) {
            shell_ctx_puts(ctx, "add device failed\n");
            return 1;
        }
        err = i2c_master_transmit(dev, buf, n, 200);
        i2c_master_bus_rm_device(dev);
        if (err != ESP_OK) {
            shell_ctx_printf(ctx, "write failed: %s\n", esp_err_to_name(err));
            return 1;
        }
        shell_ctx_printf(ctx, "wrote %u byte(s) to 0x%02lX\n", (unsigned)n, addr);
        return 0;
    }
    shell_ctx_printf(ctx, "i2c: unknown subcommand '%s'\n", argv[1]);
    return 1;
}

/* ------------------------------------------------------------------ */
/* filesystem / nvs                                                    */
/* ------------------------------------------------------------------ */

static const char *ls_cur_path;
static int ls_sort_mode; /* 0 name, 1 time, 2 size */
static bool ls_sort_rev;

static int ls_cmp_names(const void *a, const void *b)
{
    const char *na = *(const char *const *)a;
    const char *nb = *(const char *const *)b;
    int cmp = 0;
    if (ls_sort_mode == 0) {
        cmp = strcasecmp(na, nb);
    } else {
        char pa[512], pb[512];
        snprintf(pa, sizeof(pa), "%s/%s", ls_cur_path, na);
        snprintf(pb, sizeof(pb), "%s/%s", ls_cur_path, nb);
        struct stat sa, sb;
        memset(&sa, 0, sizeof(sa));
        memset(&sb, 0, sizeof(sb));
        stat(pa, &sa);
        stat(pb, &sb);
        if (ls_sort_mode == 1) cmp = (sa.st_mtime < sb.st_mtime) ? -1 : (sa.st_mtime > sb.st_mtime ? 1 : 0);
        else cmp = (sa.st_size < sb.st_size) ? -1 : (sa.st_size > sb.st_size ? 1 : 0);
        if (cmp == 0) cmp = strcasecmp(na, nb);
    }
    return ls_sort_rev ? -cmp : cmp;
}

static void ls_long_line(shell_ctx_t *ctx, const char *name, const struct stat *st, bool ok,
                         bool full_time, bool human)
{
    bool is_dir = ok && S_ISDIR(st->st_mode);
    const char *perms = !ok ? "?---------" : (is_dir ? "drwxr-xr-x" : "-rw-r--r--");
    long size = is_dir ? 4096 : (ok ? (long)st->st_size : 0);
    char line[360];
    char tbuf[48];
    char szbuf[32];
    time_t t = ok ? st->st_mtime : 0;
    struct tm tmv;
    localtime_r(&t, &tmv);
    if (human) human_size((uint64_t)size, szbuf, sizeof(szbuf));
    else snprintf(szbuf, sizeof(szbuf), "%ld", size);
    if (full_time) {
        strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tmv);
        snprintf(line, sizeof(line), "%s %d root root %s %s.000000000 +0800 %s\n", perms, is_dir ? 2 : 1,
                 szbuf, tbuf, name);
    } else {
        strftime(tbuf, sizeof(tbuf), "%a %b %e %H:%M", &tmv);
        snprintf(line, sizeof(line), "%s %d root root %s %s %s\n", perms, is_dir ? 2 : 1, szbuf, tbuf, name);
    }
    shell_ctx_puts(ctx, line);
}

static const char *vroot_etc[] = {"passwd", "group", "hostname", "hosts", "os-release", "issue",
                                  "motd", "system-release", "redhat-release", NULL};
static const char *vroot_proc[] = {"stat", "meminfo", "cpuinfo", "loadavg", "uptime", "version",
                                   "mounts", "net", NULL};
static const char *vroot_dev[] = {"null", "zero", "urandom", NULL};

static bool ls_virtual(shell_ctx_t *ctx, const char *path, bool long_fmt, bool show_all, bool full_time,
                       bool human, bool recursive)
{
    const char **list = NULL;
    bool entries_are_dirs = false;
    if (strcmp(path, "/etc") == 0) list = vroot_etc;
    else if (strcmp(path, "/proc") == 0) list = vroot_proc;
    else if (strcmp(path, "/dev") == 0) list = vroot_dev;
    else if (strcmp(path, "/proc/net") == 0) {
        static const char *netlist[] = {"dev", "tcp", "udp", "arp", NULL};
        list = netlist;
    } else {
        return false;
    }
    (void)recursive;
    if (long_fmt) shell_ctx_puts(ctx, "total 0\n");
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_mode = S_IFDIR | 0755;
    st.st_mtime = time(NULL);
    if (show_all) {
        if (long_fmt) {
            ls_long_line(ctx, ".", &st, true, full_time, human);
            ls_long_line(ctx, "..", &st, true, full_time, human);
        } else {
            shell_ctx_puts(ctx, ".  ..  ");
        }
    }
    struct stat fst;
    memset(&fst, 0, sizeof(fst));
    fst.st_mode = ((path == vroot_etc && strcmp(path, "/etc") == 0) || (path == vroot_proc && strcmp(path, "/proc") == 0) ||
                   (path == vroot_dev && strcmp(path, "/dev") == 0) || entries_are_dirs)
                      ? (S_IFDIR | 0755)
                      : S_IFREG | 0644;
    if (strcmp(path, "/etc") == 0 || strcmp(path, "/proc") == 0 || strcmp(path, "/dev") == 0)
        fst.st_mode = S_IFREG | 0644;
    for (int i = 0; list && list[i]; i++) {
        if (long_fmt) {
            ls_long_line(ctx, list[i], &fst, true, full_time, human);
        } else {
            shell_ctx_printf(ctx, "%s%s", i ? "  " : "", list[i]);
        }
    }
    if (!long_fmt) shell_ctx_puts(ctx, "\n");
    return true;
}

static void ls_print_dir(shell_ctx_t *ctx, const char *path, bool long_fmt, bool show_all, bool full_time,
                         bool human, bool recursive, int depth, bool header)
{
    if (depth > 4) return;
    if (ls_virtual(ctx, path, long_fmt, show_all, full_time, human, recursive)) return;
    DIR *d = opendir(path);
    if (!d) {
        shell_ctx_printf(ctx, "ls: cannot access '%s': No such file or directory\n", path);
        return;
    }
    if (header) shell_ctx_printf(ctx, "\n%s:\n", path);
    char *names[160];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < 160) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (!show_all && e->d_name[0] == '.') continue;
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    ls_cur_path = path;
    qsort(names, (size_t)n, sizeof(char *), ls_cmp_names);
    if (long_fmt) shell_ctx_puts(ctx, "total 0\n");
    struct stat dst;
    bool dok = (stat(path, &dst) == 0);
    if (!dok) {
        memset(&dst, 0, sizeof(dst));
        dst.st_mode = S_IFDIR | 0755;
    }
    if (show_all) {
        if (long_fmt) {
            ls_long_line(ctx, ".", &dst, true, full_time, human);
            ls_long_line(ctx, "..", &dst, true, full_time, human);
        } else {
            shell_ctx_puts(ctx, ".  ..  ");
        }
    }
    for (int i = 0; i < n; i++) {
        char full[512];
        snprintf(full, sizeof(full), "%s%s%s", path, strcmp(path, "/") == 0 ? "" : "/", names[i]);
        struct stat st;
        bool ok = (stat(full, &st) == 0);
        if (long_fmt) {
            ls_long_line(ctx, names[i], &st, ok, full_time, human);
        } else {
            shell_ctx_printf(ctx, "%s%s%s", (i ? "  " : (show_all ? "  " : "")), names[i],
                             (ok && S_ISDIR(st.st_mode)) ? "/" : "");
        }
    }
    if (!long_fmt) shell_ctx_puts(ctx, "\n");
    if (recursive) {
        for (int i = 0; i < n; i++) {
            char full[512];
            snprintf(full, sizeof(full), "%s%s%s", path, strcmp(path, "/") == 0 ? "" : "/", names[i]);
            struct stat st;
            if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
                ls_print_dir(ctx, full, long_fmt, show_all, full_time, human, recursive, depth + 1, true);
            }
        }
    }
    for (int i = 0; i < n; i++) free(names[i]);
}

static int cmd_ls(shell_ctx_t *ctx, int argc, char **argv)
{
    bool long_fmt = false, show_all = false, full_time = false, human = false, recursive = false;
    bool sort_time = false, sort_size = false, reverse = false;
    const char *arg_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            if (argv[i][1] == '-') {
                if (strcmp(argv[i], "--full-time") == 0) {
                    full_time = true;
                    long_fmt = true;
                } else if (strcmp(argv[i], "--all") == 0) {
                    show_all = true;
                } else if (strcmp(argv[i], "--human-readable") == 0) {
                    human = true;
                } else if (strcmp(argv[i], "--recursive") == 0) {
                    recursive = true;
                } else if (strcmp(argv[i], "--reverse") == 0) {
                    reverse = true;
                }
                continue;
            }
            for (char *p = argv[i] + 1; *p; p++) {
                if (*p == 'l') long_fmt = true;
                else if (*p == 'a' || *p == 'A') show_all = true;
                else if (*p == 'h') human = true;
                else if (*p == 'R') recursive = true;
                else if (*p == 't') sort_time = true;
                else if (*p == 'S') sort_size = true;
                else if (*p == 'r') reverse = true;
                else if (*p == 'F' || *p == '1') {
                    /* accepted/ignored */
                } else {
                    shell_ctx_printf(ctx, "ls: invalid option -- '%c'\n", *p);
                    return 1;
                }
            }
        } else {
            arg_path = argv[i];
        }
    }
    ls_sort_mode = sort_time ? 1 : (sort_size ? 2 : 0);
    ls_sort_rev = reverse;

    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, arg_path ? arg_path : "", path, sizeof(path));
    if (strstr(path, "/proc/") != NULL && strchr(path, '*') != NULL) {
        return 0;
    }
    if (strcmp(path, "/") == 0) {
        if (long_fmt) shell_ctx_puts(ctx, "total 0\n");
        struct stat st;
        memset(&st, 0, sizeof(st));
        st.st_mode = S_IFDIR | 0755;
        st.st_mtime = time(NULL);
        if (show_all) {
            if (long_fmt) {
                ls_long_line(ctx, ".", &st, true, full_time, human);
                ls_long_line(ctx, "..", &st, true, full_time, human);
            } else {
                shell_ctx_puts(ctx, ".  ..  ");
            }
        }
        static const char *root_dirs[] = {"apps", "storage", "etc", "home", "proc", "dev", "tmp", NULL};
        int nroot = 7;
        /* root virtual entries can be sorted by name; keep apps/storage visible */
        for (int i = 0; i < nroot; i++) {
            if (long_fmt) ls_long_line(ctx, root_dirs[i], &st, true, full_time, human);
            else shell_ctx_printf(ctx, "%s%s", i ? "  " : "", root_dirs[i]);
        }
        if (!long_fmt) shell_ctx_puts(ctx, "\n");
        if (recursive) {
            for (int i = 0; i < nroot; i++) {
                if (strcmp(root_dirs[i], "apps") == 0 || strcmp(root_dirs[i], "storage") == 0 ||
                    strcmp(root_dirs[i], "etc") == 0 || strcmp(root_dirs[i], "proc") == 0 ||
                    strcmp(root_dirs[i], "dev") == 0 || strcmp(root_dirs[i], "home") == 0 ||
                    strcmp(root_dirs[i], "tmp") == 0) {
                    char sub[64];
                    snprintf(sub, sizeof(sub), "/%s", root_dirs[i]);
                    ls_print_dir(ctx, sub, long_fmt, show_all, full_time, human, true, 1, true);
                }
            }
        }
        return 0;
    }
    ls_print_dir(ctx, path, long_fmt, show_all, full_time, human, recursive, 0, false);
    return 0;
}

static bool cat_virtual(shell_ctx_t *ctx, const char *path)
{
    if (strcmp(path, "/etc/passwd") == 0) {
        shell_ctx_puts(ctx, "root:x:0:0:root:/root:/bin/sh\nadmin:x:1000:1000:admin:/:/bin/sh\n");
        return true;
    }
    if (strcmp(path, "/etc/group") == 0) {
        shell_ctx_puts(ctx, "root:x:0:\nadmin:x:1000:\n");
        return true;
    }
    if (strcmp(path, "/etc/hostname") == 0) {
        char host[32] = "esp32s3";
        nvs_handle_t h;
        if (nvs_open("sys", NVS_READONLY, &h) == ESP_OK) {
            size_t l = sizeof(host);
            if (nvs_get_str(h, "hostname", host, &l) != ESP_OK) strlcpy(host, "esp32s3", sizeof(host));
            nvs_close(h);
        }
        shell_ctx_printf(ctx, "%s\n", host);
        return true;
    }
    if (strcmp(path, "/etc/hosts") == 0) {
        shell_ctx_puts(ctx, "127.0.0.1 localhost\n192.168.1.50 esp32s3\n");
        return true;
    }
    if (strcmp(path, "/etc/issue") == 0 || strcmp(path, "/etc/system-release") == 0 ||
        strcmp(path, "/etc/redhat-release") == 0) {
        shell_ctx_puts(ctx, "Debian GNU/Linux 13 (trixie)\n");
        return true;
    }
    if (strcmp(path, "/etc/motd") == 0) {
        shell_ctx_puts(ctx, "Welcome to ESP32-S3 Platform (Linux-like shell)\n");
        return true;
    }
    if (strcmp(path, "/etc/os-release") == 0) {
        shell_ctx_puts(ctx,
                       "PRETTY_NAME=\"Debian GNU/Linux 13 (trixie)\"\n"
                       "NAME=\"Debian GNU/Linux\"\nVERSION_ID=\"13\"\nID=debian\n");
        return true;
    }
    if (strcmp(path, "/dev/null") == 0 || strcmp(path, "/dev/zero") == 0) {
        return true;
    }
    if (strcmp(path, "/proc/stat") == 0) {
        uint64_t total, idle, busy;
        monitor_cpu_jiffies(&total, &idle, &busy);
        uint64_t user = busy * 3 / 4;
        uint64_t sys = busy - user;
        shell_ctx_printf(ctx,
                         "cpu  %llu 0 %llu %llu 0 0 0 0 0 0\n"
                         "intr 0\nctxt 0\nbtime %lld\nprocesses %u\nprocs_running 1\nprocs_blocked 0\n",
                         (unsigned long long)user, (unsigned long long)sys, (unsigned long long)idle,
                         (long long)(time(NULL) - esp_timer_get_time() / 1000000),
                         (unsigned)uxTaskGetNumberOfTasks());
        return true;
    }
    if (strcmp(path, "/proc/meminfo") == 0) {
        uint64_t tk, uk, fk;
        monitor_mem_kb(&tk, &uk, &fk);
        shell_ctx_printf(ctx,
                         "MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\n"
                         "Buffers:               0 kB\nCached:                0 kB\n"
                         "SwapCached:            0 kB\nSwapTotal:             0 kB\nSwapFree:              0 kB\n",
                         (unsigned long long)tk, (unsigned long long)fk, (unsigned long long)fk);
        return true;
    }
    if (strcmp(path, "/proc/cpuinfo") == 0) {
        esp_chip_info_t ci;
        esp_chip_info(&ci);
        shell_ctx_printf(ctx,
                         "processor\t: 0\n"
                         "BogoMIPS\t: 160.00\n"
                         "Features\t: esp32s3\n"
                         "CPU implementer\t: 0x00\n"
                         "CPU architecture: 0\n"
                         "CPU variant\t: 0x0\n"
                         "CPU part\t: 0x0\n"
                         "CPU revision\t: %d\n"
                         "\nHardware\t: ESP32-S3 (%d core%s)\n"
                         "model name\t: ESP32-S3 (revision %d.%d)\n",
                         ci.revision, ci.cores, ci.cores == 1 ? "" : "s", ci.revision / 100,
                         ci.revision % 100);
        return true;
    }
    if (strcmp(path, "/proc/version") == 0) {
        shell_ctx_puts(ctx, "Linux version 5.5.7 (ESP-IDF) #1 SMP PREEMPT xtensa\n");
        return true;
    }
    if (strcmp(path, "/proc/uptime") == 0) {
        int64_t up = esp_timer_get_time() / 1000000;
        shell_ctx_printf(ctx, "%lld.00 %lld.00\n", (long long)up, (long long)up);
        return true;
    }
    if (strcmp(path, "/proc/mounts") == 0) {
        shell_ctx_puts(ctx, "storage /storage littlefs rw 0 0\napps /apps littlefs rw 0 0\n");
        return true;
    }
    if (strcmp(path, "/proc/net/dev") == 0) {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        (void)mac;
        shell_ctx_puts(ctx,
                       "Inter-|   Receive                                                |  Transmit\n"
                       " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
                       "    lo:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n"
                       " wlan0:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n");
        return true;
    }
    if (strcmp(path, "/proc/net/tcp") == 0 || strcmp(path, "/proc/net/tcp6") == 0 ||
        strcmp(path, "/proc/net/udp") == 0 || strcmp(path, "/proc/net/arp") == 0) {
        shell_ctx_puts(ctx, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
        return true;
    }
    if (strcmp(path, "/proc/loadavg") == 0) {
        float load = monitor_load();
        shell_ctx_printf(ctx, "%.2f %.2f %.2f 1/64 %u\n", load, load, load,
                         (unsigned)uxTaskGetNumberOfTasks());
        return true;
    }
    return false;
}

static void cat_stream(shell_ctx_t *ctx, const char *data, size_t len, bool numbers, int *ln)
{
    if (!numbers) {
        if (len) ctx->write(ctx, data, len);
        return;
    }
    size_t pos = 0;
    while (pos < len) {
        const char *nl = memchr(data + pos, '\n', len - pos);
        size_t l = nl ? (size_t)(nl - (data + pos)) + 1 : len - pos;
        shell_ctx_printf(ctx, "%6d\t", ++(*ln));
        ctx->write(ctx, data + pos, l);
        pos += l;
    }
}

static int cmd_cat(shell_ctx_t *ctx, int argc, char **argv)
{
    bool numbers = false;
    int i = 1;
    if (i < argc && strcmp(argv[i], "-n") == 0) {
        numbers = true;
        i++;
    }
    int lnno = 0;
    if (i >= argc) {
        if (ctx->in_data && ctx->in_len) cat_stream(ctx, ctx->in_data, ctx->in_len, numbers, &lnno);
        return 0;
    }
    int rc = 0;
    for (; i < argc; i++) {
        char path[SHELL_PATH_MAX];
        shell_resolve_path(ctx, argv[i], path, sizeof(path));
        if (cat_virtual(ctx, path)) continue;
        FILE *f = fopen(path, "rb");
        if (!f) {
            shell_ctx_printf(ctx, "cat: %s: No such file or directory\n", path);
            rc = 1;
            continue;
        }
        char buf[1024];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
            if (numbers) {
                /* line counters across buffer boundaries are approximate for huge files */
                cat_stream(ctx, buf, n, true, &lnno);
            } else if (ctx->write) {
                ctx->write(ctx, buf, n);
            }
        }
        fclose(f);
    }
    return rc;
}

static int cmd_write(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 3) {
        shell_ctx_puts(ctx, "usage: write <file> <text>\n");
        return 1;
    }
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, argv[1], path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (!f) {
        shell_ctx_printf(ctx, "write: cannot open '%s'\n", path);
        return 1;
    }
    size_t len = strlen(argv[2]);
    size_t w = fwrite(argv[2], 1, len, f);
    fclose(f);
    if (w != len) {
        shell_ctx_puts(ctx, "write failed\n");
        return 1;
    }
    shell_ctx_printf(ctx, "wrote %u byte(s) to %s\n", (unsigned)len, path);
    return 0;
}

static bool is_virtual_dir(const char *path)
{
    static const char *vd[] = {"/", "/etc", "/proc", "/dev", "/proc/net", NULL};
    for (int i = 0; vd[i]; i++) {
        if (strcmp(path, vd[i]) == 0) return true;
    }
    return false;
}

static int cmd_cd(shell_ctx_t *ctx, int argc, char **argv)
{
    char path[SHELL_PATH_MAX];
    char old[SHELL_PATH_MAX];
    strlcpy(old, ctx->cwd, sizeof(old));
    if (argc <= 1) {
        shell_env_lookup(ctx, "HOME", path, sizeof(path));
    } else if (strcmp(argv[1], "-") == 0) {
        if (!shell_env_lookup(ctx, "OLDPWD", path, sizeof(path)) || !path[0]) {
            shell_ctx_puts(ctx, "cd: OLDPWD not set\n");
            return 1;
        }
        shell_ctx_printf(ctx, "%s\n", path);
    } else {
        shell_resolve_path(ctx, argv[1], path, sizeof(path));
    }
    if (!is_virtual_dir(path)) {
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            shell_ctx_printf(ctx, "cd: no such directory: %s\n", path);
            return 1;
        }
    }
    strlcpy(ctx->cwd, path, sizeof(ctx->cwd));
    shell_env_set(ctx, "OLDPWD", old);
    shell_env_set(ctx, "PWD", path);
    return 0;
}

static int cmd_pwd(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_ctx_printf(ctx, "%s\n", ctx->cwd[0] ? ctx->cwd : "/");
    return 0;
}

static int cmd_echo(shell_ctx_t *ctx, int argc, char **argv)
{
    bool newline = true, escapes = false;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        bool ok = true;
        for (char *p = argv[i] + 1; *p; p++) {
            if (*p != 'n' && *p != 'e' && *p != 'E') ok = false;
        }
        if (!ok) break;
        for (char *p = argv[i] + 1; *p; p++) {
            if (*p == 'n') newline = false;
            else if (*p == 'e') escapes = true;
        }
        i++;
    }
    for (int k = i; k < argc; k++) {
        if (k > i) shell_ctx_puts(ctx, " ");
        if (!escapes) {
            shell_ctx_puts(ctx, argv[k]);
            continue;
        }
        for (const char *p = argv[k]; *p; p++) {
            if (*p == '\\' && p[1]) {
                p++;
                char c = 0;
                if (*p == 'n') c = '\n';
                else if (*p == 't') c = '\t';
                else if (*p == 'r') c = '\r';
                else if (*p == '\\') c = '\\';
                else if (*p == 'a') c = '\a';
                else if (*p == 'b') c = '\b';
                if (c) shell_ctx_puts(ctx, (char[]){c, 0});
                else {
                    char tmp[3] = {'\\', *p, 0};
                    shell_ctx_puts(ctx, tmp);
                }
            } else {
                char tmp[2] = {*p, 0};
                shell_ctx_puts(ctx, tmp);
            }
        }
    }
    if (newline) shell_ctx_puts(ctx, "\n");
    return 0;
}

static int cmd_clear(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_ctx_puts(ctx, "\x1b[2J\x1b[H");
    return 0;
}

static int cmd_mv(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 3) {
        shell_ctx_puts(ctx, "usage: mv <src> <dst>\n");
        return 1;
    }
    char src[SHELL_PATH_MAX], dst[SHELL_PATH_MAX];
    shell_resolve_path(ctx, argv[1], src, sizeof(src));
    shell_resolve_path(ctx, argv[2], dst, sizeof(dst));
    if (rename(src, dst) != 0) {
        shell_ctx_printf(ctx, "mv: '%s' -> '%s' failed: errno %d\n", src, dst, errno);
        return 1;
    }
    return 0;
}

static int cmd_rm(shell_ctx_t *ctx, int argc, char **argv)
{
    bool recursive = false, force = false;
    int target_count = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (char *p = argv[i] + 1; *p; p++) {
                if (*p == 'r' || *p == 'R') recursive = true;
                else if (*p == 'f') force = true;
                else {
                    shell_ctx_printf(ctx, "rm: invalid option -- '%c'\n", *p);
                    return 1;
                }
            }
        } else {
            target_count++;
        }
    }
    if (target_count == 0) {
        shell_ctx_puts(ctx, "usage: rm [-rf] <path>...\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) continue;
        char path[SHELL_PATH_MAX];
        shell_resolve_path(ctx, argv[i], path, sizeof(path));
        if (strcmp(path, "/") == 0 || strcmp(path, "/storage") == 0 || strcmp(path, "/apps") == 0 ||
            strcmp(path, "/storage/home") == 0 || strcmp(path, "/storage/tmp") == 0) {
            shell_ctx_puts(ctx, "rm: refusing to remove a system directory\n");
            rc = 1;
            continue;
        }
        struct stat st;
        if (stat(path, &st) != 0) {
            if (force) continue;
            shell_ctx_printf(ctx, "rm: cannot remove '%s': No such file or directory\n", path);
            rc = 1;
            continue;
        }
        int r;
        if (S_ISDIR(st.st_mode)) {
            r = recursive ? remove_tree(path) : rmdir(path);
        } else {
            r = unlink(path);
        }
        if (r != 0 && !force) {
            shell_ctx_printf(ctx, "rm: cannot remove '%s': errno %d\n", path, errno);
            rc = 1;
        }
    }
    return rc;
}

static int mkdir_parents(const char *path)
{
    char tmp[SHELL_PATH_MAX];
    strlcpy(tmp, path, sizeof(tmp));
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int cmd_mkdir(shell_ctx_t *ctx, int argc, char **argv)
{
    bool parents = false;
    const char *target = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == 'p') parents = true;
        else target = argv[i];
    }
    if (!target) {
        shell_ctx_puts(ctx, "usage: mkdir [-p] <dir>\n");
        return 1;
    }
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, target, path, sizeof(path));
    int r = parents ? mkdir_parents(path) : mkdir(path, 0755);
    if (r != 0) {
        shell_ctx_printf(ctx, "mkdir: %s: errno %d\n", path, errno);
        return 1;
    }
    return 0;
}

static int cmd_df(shell_ctx_t *ctx, int argc, char **argv)
{
    bool human = false;
    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "-h") == 0) human = true;
    }
    const char *labels[] = {"storage", "apps"};
    const char *paths[] = {"/storage", "/apps"};
    if (human) shell_ctx_puts(ctx, "Filesystem      Size  Used Avail Use% Mounted on\n");
    else shell_ctx_puts(ctx, "Filesystem     1K-blocks    Used Available Use% Mounted on\n");
    for (int i = 0; i < 2; i++) {
        size_t total = 0, used = 0;
        esp_err_t err = esp_littlefs_info(labels[i], &total, &used);
        if (err == ESP_OK) {
            unsigned tk = (unsigned)(total / 1024);
            unsigned uk = (unsigned)(used / 1024);
            unsigned ak = tk > uk ? tk - uk : 0;
            unsigned pct = tk ? (uk * 100 + tk - 1) / tk : 0;
            if (human) {
                char ts[16], us[16], as[16];
                human_size(total, ts, sizeof(ts));
                human_size(used, us, sizeof(us));
                human_size(total - used, as, sizeof(as));
                shell_ctx_printf(ctx, "%-14s %5s %5s %5s %3u%% %s\n", labels[i], ts, us, as, pct, paths[i]);
            } else {
                shell_ctx_printf(ctx, "%-14s %8u %7u %9u %3u%% %s\n", labels[i], tk, uk, ak, pct, paths[i]);
            }
        } else {
            shell_ctx_printf(ctx, "%-14s not mounted (%s) %s\n", labels[i], esp_err_to_name(err), paths[i]);
        }
    }
    return 0;
}

static int cmd_nvs(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: nvs get <ns> <key> | set <ns> <key> <value> | erase <ns> <key>\n");
        return 1;
    }
    if (strcmp(argv[1], "get") == 0 && argc >= 4) {
        nvs_handle_t h;
        if (nvs_open(argv[2], NVS_READONLY, &h) != ESP_OK) {
            shell_ctx_printf(ctx, "ns '%s' not found\n", argv[2]);
            return 1;
        }
        char val[256];
        size_t len = sizeof(val);
        esp_err_t err = nvs_get_str(h, argv[3], val, &len);
        if (err != ESP_OK) {
            err = nvs_get_u8(h, argv[3], (uint8_t *)val);
            if (err == ESP_OK) {
                nvs_close(h);
                shell_ctx_printf(ctx, "%s = %u\n", argv[3], (unsigned)(uint8_t)val[0]);
                return 0;
            }
            nvs_close(h);
            shell_ctx_printf(ctx, "not found (%s)\n", esp_err_to_name(err));
            return 1;
        }
        nvs_close(h);
        shell_ctx_printf(ctx, "%s = %s\n", argv[3], val);
        return 0;
    }
    if (strcmp(argv[1], "set") == 0 && argc >= 5) {
        nvs_handle_t h;
        if (nvs_open(argv[2], NVS_READWRITE, &h) != ESP_OK) {
            shell_ctx_puts(ctx, "open nvs failed\n");
            return 1;
        }
        esp_err_t err = nvs_set_str(h, argv[3], argv[4]);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
        shell_ctx_printf(ctx, err == ESP_OK ? "ok\n" : "error: %s\n", esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "erase") == 0 && argc >= 4) {
        nvs_handle_t h;
        if (nvs_open(argv[2], NVS_READWRITE, &h) != ESP_OK) {
            shell_ctx_puts(ctx, "open nvs failed\n");
            return 1;
        }
        esp_err_t err = nvs_erase_key(h, argv[3]);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
        shell_ctx_printf(ctx, err == ESP_OK ? "ok\n" : "error: %s\n", esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    shell_ctx_puts(ctx, "usage: nvs get <ns> <key> | set <ns> <key> <value> | erase <ns> <key>\n");
    return 1;
}

/* ------------------------------------------------------------------ */
/* services                                                            */
/* ------------------------------------------------------------------ */

static int cmd_svc(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: svc list|start <n>|stop <n>|restart <n>|status <n>|enable <n>|disable <n>\n");
        return 1;
    }
    if (strcmp(argv[1], "list") == 0) {
        shell_ctx_printf(ctx, "%-8s %-6s %-7s %s\n", "NAME", "STATE", "AUTO", "DESCRIPTION");
        for (int i = 0; i < svc_count(); i++) {
            const svc_desc_t *d = svc_get(i);
            shell_ctx_printf(ctx, "%-8s %-6s %-7s %s\n", d->name,
                             svc_is_running(d->name) ? "on" : "off",
                             svc_is_enabled(d->name) ? "enabled" : "disabled", d->desc);
        }
        return 0;
    }
    if (argc < 3) {
        shell_ctx_puts(ctx, "missing service name\n");
        return 1;
    }
    const char *name = argv[2];
    if (!svc_find(name)) {
        shell_ctx_printf(ctx, "unknown service '%s'\n", name);
        return 1;
    }
    if (strcmp(argv[1], "status") == 0) {
        const svc_desc_t *d = svc_find(name);
        shell_ctx_printf(ctx, "name: %s\nstate: %s\nauto-start: %s\ndesc: %s\n", d->name,
                         svc_is_running(name) ? "running" : "stopped",
                         svc_is_enabled(name) ? "enabled" : "disabled", d->desc);
        return 0;
    }
    if (strcmp(argv[1], "start") == 0 || strcmp(argv[1], "stop") == 0 ||
        strcmp(argv[1], "restart") == 0) {
        esp_err_t err;
        if (argv[1][0] == 's' && argv[1][1] == 't' && argv[1][2] == 'a') {
            err = svc_start(name);
        } else if (argv[1][0] == 's') {
            err = svc_stop(name);
        } else {
            err = svc_restart(name);
        }
        if (err != ESP_OK) {
            shell_ctx_printf(ctx, "%s %s failed: %s\n", argv[1], name, esp_err_to_name(err));
            return 1;
        }
        shell_ctx_printf(ctx, "%s %s: ok\n", argv[1], name);
        return 0;
    }
    if (strcmp(argv[1], "enable") == 0 || strcmp(argv[1], "disable") == 0) {
        bool en = strcmp(argv[1], "enable") == 0;
        esp_err_t err = svc_set_enabled(name, en);
        if (err != ESP_OK) {
            shell_ctx_printf(ctx, "error: %s\n", esp_err_to_name(err));
            return 1;
        }
        shell_ctx_printf(ctx, "%s %s: ok\n", argv[1], name);
        return 0;
    }
    shell_ctx_printf(ctx, "svc: unknown subcommand '%s'\n", argv[1]);
    return 1;
}

/* ------------------------------------------------------------------ */
/* ssh / ota                                                           */
/* ------------------------------------------------------------------ */

static int cmd_passwd(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2 || strlen(argv[1]) < 4) {
        shell_ctx_puts(ctx, "usage: passwd <new-password>  (at least 4 characters; changes current user's password)\n");
        return 1;
    }
    const char *user = (ctx->username && ctx->username[0]) ? ctx->username : "admin";
    esp_err_t err = auth_set_password(user, argv[1]);
    if (err != ESP_OK) {
        shell_ctx_printf(ctx, "failed: %s\n", esp_err_to_name(err));
        return 1;
    }
    shell_ctx_printf(ctx, "password updated for user '%s'\n", user);
    return 0;
}

static int cmd_ssh(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0 || strcmp(argv[1], "fingerprint") == 0) {
        shell_ctx_printf(ctx, "service: %s, port: %d\n", svc_is_running("ssh") ? "running" : "stopped",
                         ssh_get_port());
        shell_ctx_printf(ctx, "host key: ecdsa-sha2-nistp256\n");
        shell_ctx_printf(ctx, "fingerprint (hex):  %s\n", ssh_fingerprint_hex());
        shell_ctx_printf(ctx, "fingerprint (b64):  SHA256:%s\n", ssh_fingerprint_base64());
        shell_ctx_printf(ctx, "admin password: %s\n",
                         ssh_has_custom_password() ? "custom" : "DEFAULT 'esp32s3' (change with passwd)");
        shell_ctx_printf(ctx, "users: %d (manage with 'user list|add|del|passwd')\n", auth_count());
        return 0;
    }
    if (strcmp(argv[1], "port") == 0) {
        if (argc < 3) {
            shell_ctx_printf(ctx, "ssh port: %d\n", ssh_get_port());
            return 0;
        }
        long p;
        if (shell_parse_int(argv[2], &p) != 0 || p < 1 || p > 65535) {
            shell_ctx_puts(ctx, "invalid port\n");
            return 1;
        }
        esp_err_t err = ssh_set_port((int)p);
        if (err != ESP_OK) {
            shell_ctx_printf(ctx, "error: %s\n", esp_err_to_name(err));
            return 1;
        }
        shell_ctx_printf(ctx, "port saved: %ld (run 'svc restart ssh' to apply)\n", p);
        return 0;
    }
    shell_ctx_printf(ctx, "ssh: unknown subcommand '%s'\n", argv[1]);
    return 1;
}

static void ota_progress_cb(int pct, void *user)
{
    shell_ctx_t *ctx = (shell_ctx_t *)user;
    shell_ctx_printf(ctx, "  %d%%\n", pct);
}

static int cmd_ota(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: ota <http(s)://.../firmware.bin> | ota status\n");
        return 1;
    }
    if (strcmp(argv[1], "status") == 0) {
        char r[16], b[16], n[16];
        otamgr_status(r, sizeof(r), b, sizeof(b), n, sizeof(n));
        shell_ctx_printf(ctx, "running partition: %s\nboot partition: %s\nnext update: %s\n", r, b, n);
        return 0;
    }
    char err[128] = "";
    shell_ctx_printf(ctx, "OTA from %s ...\n", argv[1]);
    esp_err_t e = otamgr_update_from_url(argv[1], ota_progress_cb, ctx, err, sizeof(err));
    if (e != ESP_OK) {
        shell_ctx_printf(ctx, "OTA failed: %s\n", err[0] ? err : esp_err_to_name(e));
        return 1;
    }
    shell_ctx_puts(ctx, "OTA image written. Run 'reboot' to apply.\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* registration                                                        */
/* ------------------------------------------------------------------ */

static int cmd_sleep(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: sleep <seconds>\n");
        return 1;
    }
    int sec = atoi(argv[1]);
    if (sec < 0) sec = 0;
    if (sec > 30) sec = 30;
    vTaskDelay(pdMS_TO_TICKS(sec * 1000));
    return 0;
}

static int cmd_top(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    int64_t up = esp_timer_get_time() / 1000000;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    uint64_t total, idle, busy;
    monitor_cpu_jiffies(&total, &idle, &busy);
    static uint64_t prev_total, prev_idle;
    static bool have_prev;
    uint64_t dt = total - prev_total;
    uint64_t di = idle - prev_idle;
    float busy_pct;
    if (have_prev && dt > 0) {
        busy_pct = (1.0f - (float)di / (float)dt) * 100.0f;
    } else {
        busy_pct = total ? (1.0f - (float)idle / (float)total) * 100.0f : 0.0f;
    }
    prev_total = total;
    prev_idle = idle;
    have_prev = true;
    if (busy_pct < 0) busy_pct = 0;
    if (busy_pct > 100) busy_pct = 100;
    float us = busy_pct * 0.75f;
    float sy = busy_pct - us;
    float idpct = 100.0f - busy_pct;
    int days = (int)(up / 86400);
    int hh = (int)((up % 86400) / 3600);
    int mm = (int)((up % 3600) / 60);
    char upstr[64];
    if (days > 0) snprintf(upstr, sizeof(upstr), "%d days, %2d:%02d", days, hh, mm);
    else snprintf(upstr, sizeof(upstr), "%2d:%02d", hh, mm);
    float load = monitor_load();
    static TaskStatus_t tasks[32];
    UBaseType_t ntasks = uxTaskGetSystemState(tasks, 32, NULL);
    uint64_t tk, uk, fk;
    monitor_mem_kb(&tk, &uk, &fk);
    shell_ctx_printf(ctx,
        "top - %02d:%02d:%02d up %s,  1 user,  load average: %.2f, %.2f, %.2f\n"
        "Tasks: %3u total,   1 running, %3u sleeping,   0 stopped,   0 zombie\n"
        "%%Cpu(s): %5.1f us, %5.1f sy,  0.0 ni, %5.1f id,  0.0 wa,  0.0 hi,  0.0 si,  0.0 st\n"
        "KiB Mem : %8llu total, %8llu free, %8llu used, %8llu buff/cache\n"
        "KiB Swap: %8llu total, %8llu free, %8llu used. %8llu avail Mem\n\n"
        "    PID USER      PR  NI    VIRT    RES    SHR S  %%CPU  %%MEM     TIME+ COMMAND\n",
        tm.tm_hour, tm.tm_min, tm.tm_sec, upstr, load, load, load,
        (unsigned)ntasks, (unsigned)(ntasks > 1 ? ntasks - 1 : 0),
        us, sy, idpct, (unsigned long long)tk, (unsigned long long)fk,
        (unsigned long long)uk, 0ULL, 0ULL, 0ULL, 0ULL, (unsigned long long)fk);
    for (UBaseType_t i = 0; i < ntasks; i++) {
        shell_ctx_printf(ctx, "%7u root      20   0    1024    512    256 S   0.0   0.1   0:00.00 %s\n",
                         (unsigned)tasks[i].xTaskNumber, tasks[i].pcTaskName);
    }
    return 0;
}

static int cmd_export(shell_ctx_t *ctx, int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq) {
            char name[32];
            size_t nl = (size_t)(eq - argv[i]);
            if (nl >= sizeof(name)) nl = sizeof(name) - 1;
            memcpy(name, argv[i], nl);
            name[nl] = 0;
            if (shell_env_set(ctx, name, eq + 1) != 0) {
                shell_ctx_printf(ctx, "export: invalid variable '%s'\n", name);
                return 1;
            }
        } else {
            char val[128];
            if (shell_env_lookup(ctx, argv[i], val, sizeof(val))) {
                shell_ctx_printf(ctx, "%s=%s\n", argv[i], val);
            }
        }
    }
    return 0;
}

static int cmd_getconf(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "LONG_BIT") == 0) {
        shell_ctx_puts(ctx, "32\n");
    } else {
        shell_ctx_puts(ctx, "32\n");
    }
    return 0;
}

static int cmd_ss(shell_ctx_t *ctx, int argc, char **argv)
{
    bool no_header = false;
    for (int i = 1; i < argc; i++) {
        if (strchr(argv[i], 'H')) {
            no_header = true;
        }
    }
    if (!no_header) {
        shell_ctx_puts(ctx, "Netid State  Recv-Q Send-Q Local Address:Port Peer Address:Port Process\n");
    }
    shell_ctx_puts(ctx, "tcp   LISTEN 0      8           0.0.0.0:22        0.0.0.0:*         users:((\"ssh\",pid=1,fd=3))\n");
    shell_ctx_puts(ctx, "tcp   LISTEN 0      8           0.0.0.0:80        0.0.0.0:*         users:((\"httpd\",pid=2,fd=4))\n");
    return 0;
}

static int cmd_netstat(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_ctx_puts(ctx, "Active Internet connections (only servers)\n");
    shell_ctx_puts(ctx, "Proto Recv-Q Send-Q Local Address           Foreign Address         State       PID/Program name\n");
    shell_ctx_puts(ctx, "tcp        0      0 0.0.0.0:22              0.0.0.0:*               LISTEN      -\n");
    shell_ctx_puts(ctx, "tcp        0      0 0.0.0.0:80              0.0.0.0:*               LISTEN      -\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* extended POSIX-like commands                                        */
/* ------------------------------------------------------------------ */

static bool cmd_wildcard(const char *pat, const char *str)
{
    if (*pat == 0) return *str == 0;
    if (*pat == '*') {
        while (*pat == '*') pat++;
        if (*pat == 0) return true;
        for (const char *s = str; ; s++) {
            if (cmd_wildcard(pat, s)) return true;
            if (*s == 0) break;
        }
        return false;
    }
    if (*pat == '?') return *str ? cmd_wildcard(pat + 1, str + 1) : false;
    return (*pat == *str) ? cmd_wildcard(pat + 1, str + 1) : false;
}

static int cmd_cmp_str_ptr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static char *read_whole_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) sz = 0;
    if (sz > 1024 * 1024) sz = 1024 * 1024;
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = 0;
    fclose(f);
    if (out_len) *out_len = n;
    return buf;
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} mem_sink_t;

static void mem_sink_write(shell_ctx_t *ctx, const char *data, size_t len)
{
    mem_sink_t *m = (mem_sink_t *)ctx->user;
    if (!m) return;
    if (m->len + len + 1 > m->cap) {
        size_t ncap = m->cap ? m->cap * 2 : 1024;
        while (ncap < m->len + len + 1) ncap *= 2;
        char *nb = realloc(m->buf, ncap);
        if (!nb) return;
        m->buf = nb;
        m->cap = ncap;
    }
    memcpy(m->buf + m->len, data, len);
    m->len += len;
    m->buf[m->len] = 0;
}

static char *virtual_read(shell_ctx_t *ctx, const char *rp, size_t *out_len)
{
    mem_sink_t m = {0};
    shell_ctx_t mc = *ctx;
    mc.write = mem_sink_write;
    mc.user = &m;
    if (!cat_virtual(&mc, rp)) {
        free(m.buf);
        return NULL;
    }
    if (!m.buf) m.buf = strdup("");
    if (out_len) *out_len = m.len;
    return m.buf;
}

static char *load_input(shell_ctx_t *ctx, const char *patharg, size_t *out_len)
{
    if (patharg) {
        char rp[SHELL_PATH_MAX];
        shell_resolve_path(ctx, patharg, rp, sizeof(rp));
        char *vbuf = virtual_read(ctx, rp, out_len);
        if (vbuf) return vbuf;
        char *buf = read_whole_file(rp, out_len);
        if (!buf) {
            shell_ctx_printf(ctx, "%s: cannot open '%s'\n", "error", rp);
        }
        return buf;
    }
    if (ctx->in_data) {
        size_t n = ctx->in_len;
        char *buf = malloc(n + 1);
        if (!buf) return NULL;
        memcpy(buf, ctx->in_data, n);
        buf[n] = 0;
        if (out_len) *out_len = n;
        return buf;
    }
    if (out_len) *out_len = 0;
    return strdup("");
}

static void human_size(uint64_t sz, char *out, size_t cap)
{
    if (sz >= 1024ULL * 1024 * 1024) snprintf(out, cap, "%.1fG", (double)sz / (1024.0 * 1024 * 1024));
    else if (sz >= 1024ULL * 1024) snprintf(out, cap, "%.1fM", (double)sz / (1024.0 * 1024));
    else if (sz >= 1024ULL) snprintf(out, cap, "%.1fK", (double)sz / 1024.0);
    else snprintf(out, cap, "%llu", (unsigned long long)sz);
}

static int list_children(const char *path, char *names[], int max)
{
    DIR *d = opendir(path);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < max) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        names[n] = strdup(e->d_name);
        if (names[n]) n++;
    }
    closedir(d);
    return n;
}

static int copy_regular_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in);
            fclose(out);
            return -1;
        }
    }
    fclose(in);
    fclose(out);
    return 0;
}

static int copy_tree(const char *src, const char *dst)
{
    struct stat st;
    if (stat(src, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) {
        return copy_regular_file(src, dst);
    }
    if (mkdir(dst, 0755) != 0 && errno != EEXIST) return -1;
    char *names[64];
    int n = list_children(src, names, 64);
    int rc = 0;
    for (int i = 0; i < n; i++) {
        char s2[320], d2[320];
        snprintf(s2, sizeof(s2), "%.240s/%.60s", src, names[i]);
        snprintf(d2, sizeof(d2), "%.240s/%.60s", dst, names[i]);
        if (copy_tree(s2, d2) != 0) rc = -1;
        free(names[i]);
    }
    return rc;
}

static int remove_tree(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (S_ISDIR(st.st_mode)) {
        char *names[64];
        int n = list_children(path, names, 64);
        for (int i = 0; i < n; i++) {
            char p2[320];
            snprintf(p2, sizeof(p2), "%.240s/%.60s", path, names[i]);
            remove_tree(p2);
            free(names[i]);
        }
        return rmdir(path);
    }
    return unlink(path);
}

static int cmd_cp(shell_ctx_t *ctx, int argc, char **argv)
{
    bool recursive = false;
    const char *args[4];
    int n = 0;
    for (int i = 1; i < argc && n < 4; i++) {
        if (argv[i][0] == '-' && argv[i][1] == 'r') {
            recursive = true;
        } else {
            args[n++] = argv[i];
        }
    }
    if (n < 2) {
        shell_ctx_puts(ctx, "usage: cp [-r] <src> <dst>\n");
        return 1;
    }
    char src[SHELL_PATH_MAX], dst[SHELL_PATH_MAX];
    shell_resolve_path(ctx, args[0], src, sizeof(src));
    shell_resolve_path(ctx, args[1], dst, sizeof(dst));
    char final_dst[512];
    struct stat dst_st;
    strlcpy(final_dst, dst, sizeof(final_dst));
    if (stat(dst, &dst_st) == 0 && S_ISDIR(dst_st.st_mode)) {
        const char *base = strrchr(src, '/');
        base = base ? base + 1 : src;
        snprintf(final_dst, sizeof(final_dst), "%s%s%s", dst,
                 (dst[0] && dst[strlen(dst) - 1] == '/') ? "" : "/", base);
    }
    struct stat src_st;
    if (stat(src, &src_st) != 0) {
        shell_ctx_printf(ctx, "cp: cannot stat '%s': errno %d\n", src, errno);
        return 1;
    }
    if (S_ISDIR(src_st.st_mode) && !recursive) {
        shell_ctx_puts(ctx, "cp: -r not specified; omitting directory\n");
        return 1;
    }
    if (copy_tree(src, final_dst) != 0) {
        shell_ctx_printf(ctx, "cp: copy failed: errno %d\n", errno);
        return 1;
    }
    return 0;
}

static int cmd_touch(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: touch <file>...\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        char path[SHELL_PATH_MAX];
        shell_resolve_path(ctx, argv[i], path, sizeof(path));
        FILE *f = fopen(path, "ab");
        if (!f) {
            shell_ctx_printf(ctx, "touch: cannot touch '%s': errno %d\n", path, errno);
            rc = 1;
        } else {
            fclose(f);
        }
    }
    return rc;
}

static int cmd_stat(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: stat <file>\n");
        return 1;
    }
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, argv[1], path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) {
        shell_ctx_printf(ctx, "stat: cannot stat '%s': errno %d\n", path, errno);
        return 1;
    }
    bool is_dir = S_ISDIR(st.st_mode);
    char t1[64], t2[64], t3[64];
    struct tm tm;
    localtime_r(&st.st_mtime, &tm);
    strftime(t1, sizeof(t1), "%Y-%m-%d %H:%M:%S %z", &tm);
    localtime_r(&st.st_atime, &tm);
    strftime(t2, sizeof(t2), "%Y-%m-%d %H:%M:%S %z", &tm);
    localtime_r(&st.st_ctime, &tm);
    strftime(t3, sizeof(t3), "%Y-%m-%d %H:%M:%S %z", &tm);
    shell_ctx_printf(ctx,
                     "  File: %s\n  Size: %-10ld Blocks: 8          IO Block: 4096   %s\n"
                     "Device: 0,0      Inode: %lu        Links: 1\n"
                     "Access: (0%o/%s)  Uid: (    0/    root)   Gid: (    0/    root)\n"
                     "Access: %s\nModify: %s\nChange: %s\n",
                     path, (long)st.st_size, is_dir ? "directory" : "regular file",
                     (unsigned long)st.st_ino, is_dir ? 755 : 644,
                     is_dir ? "drwxr-xr-x" : "-rw-r--r--", t2, t1, t3);
    return 0;
}

static uint64_t du_walk(const char *path, int depth)
{
    if (depth > 10) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    uint64_t total = (uint64_t)st.st_size;
    if (S_ISDIR(st.st_mode)) {
        char *names[64];
        int n = list_children(path, names, 64);
        for (int i = 0; i < n; i++) {
            char p2[320];
            snprintf(p2, sizeof(p2), "%.240s/%.60s", path, names[i]);
            total += du_walk(p2, depth + 1);
            free(names[i]);
        }
    }
    return total;
}

static int cmd_du(shell_ctx_t *ctx, int argc, char **argv)
{
    bool summary = false, human = false;
    const char *target = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0) summary = true;
        else if (strcmp(argv[i], "-h") == 0) human = true;
        else if (argv[i][0] == '-' && argv[i][1] && strchr(argv[i], 's')) { summary = true; if (strchr(argv[i], 'h')) human = true; }
        else target = argv[i];
    }
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, target ? target : ".", path, sizeof(path));
    uint64_t total = du_walk(path, 0);
    char hb[32];
    if (human) {
        human_size(total, hb, sizeof(hb));
        shell_ctx_printf(ctx, "%s\t%s\n", hb, path);
    } else {
        shell_ctx_printf(ctx, "%llu\t%s\n", (unsigned long long)(total / 1024), path);
    }
    return 0;
}

static bool name_match(const char *name, const char *pat)
{
    if (!pat) return true;
    return cmd_wildcard(pat, name);
}

static void find_walk(shell_ctx_t *ctx, const char *path, const char *name_pat, int type, int depth)
{
    if (depth > 10) return;
    struct stat st;
    if (stat(path, &st) != 0) return;
    bool is_dir = S_ISDIR(st.st_mode);
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (name_match(base, name_pat) && (type == 0 || (type == 'd' && is_dir) || (type == 'f' && !is_dir))) {
        shell_ctx_printf(ctx, "%s\n", path);
    }
    if (is_dir) {
        char *names[64];
        int n = list_children(path, names, 64);
        for (int i = 0; i < n; i++) {
            char p2[320];
            snprintf(p2, sizeof(p2), "%.240s%s%.60s", path, strcmp(path, "/") == 0 ? "" : "/", names[i]);
            find_walk(ctx, p2, name_pat, type, depth + 1);
            free(names[i]);
        }
    }
}

static int cmd_find(shell_ctx_t *ctx, int argc, char **argv)
{
    const char *start = ".";
    const char *name_pat = NULL;
    int type = 0;
    int i = 1;
    if (i < argc && argv[i][0] != '-') start = argv[i++];
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-name") == 0 && i + 1 < argc) name_pat = argv[++i];
        else if (strcmp(argv[i], "-type") == 0 && i + 1 < argc) {
            i++;
            if (argv[i][0]) type = argv[i][0];
        }
    }
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, start, path, sizeof(path));
    if (strcmp(path, "/etc") == 0 || strcmp(path, "/proc") == 0 || strcmp(path, "/dev") == 0) {
        static const char *v_etc[] = {"passwd", "group", "hostname", "hosts", "os-release", "issue",
                                      "motd", "system-release", "redhat-release", NULL};
        static const char *v_proc[] = {"stat", "meminfo", "cpuinfo", "loadavg", "uptime", "version",
                                       "mounts", "net", NULL};
        static const char *v_dev[] = {"null", "zero", "urandom", NULL};
        const char **list = (strcmp(path, "/etc") == 0) ? v_etc : (strcmp(path, "/proc") == 0 ? v_proc : v_dev);
        for (int k = 0; list[k]; k++) {
            if (type == 'd') continue;
            if (name_match(list[k], name_pat)) shell_ctx_printf(ctx, "%s/%s\n", path, list[k]);
        }
        return 0;
    }
    find_walk(ctx, path, name_pat, type, 0);
    return 0;
}

static void tree_walk(shell_ctx_t *ctx, const char *path, const char *prefix, int depth)
{
    if (depth > 4) return;
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *e;
    int count = 0;
    char *names[128];
    int n = 0;
    while ((e = readdir(d)) != NULL && n < 128) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof(char *), cmd_cmp_str_ptr);
    for (int i = 0; i < n; i++) {
        char p2[512];
        snprintf(p2, sizeof(p2), "%s%s%s", path, strcmp(path, "/") == 0 ? "" : "/", names[i]);
        struct stat st;
        bool is_dir = (stat(p2, &st) == 0 && S_ISDIR(st.st_mode));
        bool last = (i == n - 1);
        shell_ctx_printf(ctx, "%s%s%s%s\n", prefix, last ? "`-- " : "|-- ", names[i], is_dir ? "/" : "");
        if (is_dir) {
            char pfx[560];
            snprintf(pfx, sizeof(pfx), "%s%s", prefix, last ? "    " : "|   ");
            tree_walk(ctx, p2, pfx, depth + 1);
            count++;
        }
        free(names[i]);
    }
    (void)count;
}

static int cmd_tree(shell_ctx_t *ctx, int argc, char **argv)
{
    const char *arg = (argc > 1 && argv[1][0] != '-') ? argv[1] : ".";
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, arg, path, sizeof(path));
    shell_ctx_printf(ctx, "%s\n", path);
    tree_walk(ctx, path, "", 0);
    return 0;
}

static int cmd_basename(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) return 1;
    char tmp[256];
    strlcpy(tmp, argv[1], sizeof(tmp));
    size_t n = strlen(tmp);
    while (n > 1 && tmp[n - 1] == '/') tmp[--n] = 0;
    char *s = strrchr(tmp, '/');
    shell_ctx_printf(ctx, "%s\n", s ? s + 1 : tmp);
    return 0;
}

static int cmd_dirname(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) return 1;
    char tmp[256];
    strlcpy(tmp, argv[1], sizeof(tmp));
    size_t n = strlen(tmp);
    while (n > 1 && tmp[n - 1] == '/') tmp[--n] = 0;
    char *s = strrchr(tmp, '/');
    if (!s) {
        shell_ctx_puts(ctx, ".\n");
    } else if (s == tmp) {
        shell_ctx_puts(ctx, "/\n");
    } else {
        *s = 0;
        shell_ctx_printf(ctx, "%s\n", tmp);
    }
    return 0;
}

static int cmd_realpath(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) return 1;
    char p[SHELL_PATH_MAX];
    shell_resolve_path(ctx, argv[1], p, sizeof(p));
    shell_ctx_printf(ctx, "%s\n", p);
    return 0;
}

/* ---- text utilities ---- */

static int cmd_grep(shell_ctx_t *ctx, int argc, char **argv)
{
    bool icase = false, numbers = false, invert = false, count_only = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        for (char *p = argv[i] + 1; *p; p++) {
            if (*p == 'i') icase = true;
            else if (*p == 'n') numbers = true;
            else if (*p == 'v') invert = true;
            else if (*p == 'c') count_only = true;
        }
    }
    if (i >= argc) {
        shell_ctx_puts(ctx, "usage: grep [-i] [-n] [-v] [-c] <pattern> [file...]\n");
        return 1;
    }
    const char *pat = argv[i++];
    int matched_total = 0;
    int rc = 1;
    int nfiles = argc - i;
    if (nfiles <= 0) {
        size_t len = 0;
        char *buf = load_input(ctx, NULL, &len);
        if (!buf) return 1;
        int ln = 0;
        char *save = NULL;
        for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            ln++;
            bool hit = false;
            if (icase) {
                char a[256], b[512];
                strlcpy(a, pat, sizeof(a));
                strlcpy(b, line, sizeof(b));
                for (char *q = a; *q; q++) *q = (char)tolower((unsigned char)*q);
                for (char *q = b; *q; q++) *q = (char)tolower((unsigned char)*q);
                hit = strstr(b, a) != NULL;
            } else {
                hit = strstr(line, pat) != NULL;
            }
            if (invert) hit = !hit;
            if (hit) {
                matched_total++;
                rc = 0;
                if (!count_only) {
                    if (numbers) shell_ctx_printf(ctx, "%d:", ln);
                    shell_ctx_printf(ctx, "%s\n", line);
                }
            }
        }
        free(buf);
        if (count_only) shell_ctx_printf(ctx, "%d\n", matched_total);
        return rc;
    }
    for (int fi = i; fi < argc; fi++) {
        size_t len = 0;
        char *buf = load_input(ctx, argv[fi], &len);
        if (!buf) continue;
        int ln = 0;
        char *save = NULL;
        for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            ln++;
            bool hit = false;
            if (icase) {
                char a[256], b[512];
                strlcpy(a, pat, sizeof(a));
                strlcpy(b, line, sizeof(b));
                for (char *q = a; *q; q++) *q = (char)tolower((unsigned char)*q);
                for (char *q = b; *q; q++) *q = (char)tolower((unsigned char)*q);
                hit = strstr(b, a) != NULL;
            } else {
                hit = strstr(line, pat) != NULL;
            }
            if (invert) hit = !hit;
            if (hit) {
                matched_total++;
                rc = 0;
                if (!count_only) {
                    if (nfiles > 1) shell_ctx_printf(ctx, "%s:", argv[fi]);
                    if (numbers) shell_ctx_printf(ctx, "%d:", ln);
                    shell_ctx_printf(ctx, "%s\n", line);
                }
            }
        }
        free(buf);
    }
    if (count_only) shell_ctx_printf(ctx, "%d\n", matched_total);
    return rc;
}

static int cmd_head(shell_ctx_t *ctx, int argc, char **argv)
{
    int nlines = 10;
    int i = 1;
    if (i < argc && strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
        nlines = atoi(argv[i + 1]);
        i += 2;
    } else if (i < argc && argv[i][0] == '-' && isdigit((unsigned char)argv[i][1])) {
        nlines = atoi(argv[i] + 1);
        i++;
    }
    const char *file = (i < argc) ? argv[i] : NULL;
    size_t len = 0;
    char *buf = load_input(ctx, file, &len);
    if (!buf) return 1;
    int ln = 0;
    for (char *p = buf; *p && ln < nlines; ) {
        char *nl = strchr(p, '\n');
        if (nl) {
            ctx->write(ctx, p, (size_t)(nl - p + 1));
            p = nl + 1;
        } else {
            shell_ctx_puts(ctx, p);
            shell_ctx_puts(ctx, "\n");
            break;
        }
        ln++;
    }
    free(buf);
    return 0;
}

static int cmd_tail(shell_ctx_t *ctx, int argc, char **argv)
{
    int nlines = 10;
    int i = 1;
    if (i < argc && strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
        nlines = atoi(argv[i + 1]);
        i += 2;
    } else if (i < argc && argv[i][0] == '-' && isdigit((unsigned char)argv[i][1])) {
        nlines = atoi(argv[i] + 1);
        i++;
    }
    const char *file = (i < argc) ? argv[i] : NULL;
    size_t len = 0;
    char *buf = load_input(ctx, file, &len);
    if (!buf) return 1;
    char *starts[256];
    int n = 0;
    starts[n++] = buf;
    for (char *p = buf; *p; p++) {
        if (*p == '\n' && p[1]) {
            if (n < 256) starts[n++] = p + 1;
            else {
                memmove(starts, starts + 1, sizeof(char *) * 255);
                starts[255] = p + 1;
            }
        }
    }
    int from = n > nlines ? n - nlines : 0;
    for (int k = from; k < n; k++) {
        char *p = starts[k];
        char *nl = strchr(p, '\n');
        if (nl) ctx->write(ctx, p, (size_t)(nl - p + 1));
        else {
            shell_ctx_puts(ctx, p);
            shell_ctx_puts(ctx, "\n");
        }
    }
    free(buf);
    return 0;
}

static int cmd_wc(shell_ctx_t *ctx, int argc, char **argv)
{
    bool lflag = false, wflag = false, cflag = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        for (char *p = argv[i] + 1; *p; p++) {
            if (*p == 'l') lflag = true;
            else if (*p == 'w') wflag = true;
            else if (*p == 'c') cflag = true;
        }
    }
    bool any = lflag || wflag || cflag;
    if (!any) lflag = wflag = cflag = true;
    const char *file = (i < argc) ? argv[i] : NULL;
    size_t len = 0;
    char *buf = load_input(ctx, file, &len);
    if (!buf) return 1;
    size_t lines = 0, words = 0;
    bool inword = false;
    for (size_t k = 0; k < len; k++) {
        char ch = buf[k];
        if (ch == '\n') lines++;
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
            inword = false;
        } else if (!inword) {
            inword = true;
            words++;
        }
    }
    if (lflag) shell_ctx_printf(ctx, "%zu ", lines);
    if (wflag) shell_ctx_printf(ctx, "%zu ", words);
    if (cflag) shell_ctx_printf(ctx, "%zu ", len);
    shell_ctx_printf(ctx, "%s\n", file ? file : "");
    free(buf);
    return 0;
}

static int cmp_lines(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int cmd_sort(shell_ctx_t *ctx, int argc, char **argv)
{
    bool rev = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strchr(argv[i], 'r')) rev = true;
    }
    const char *file = (i < argc) ? argv[i] : NULL;
    size_t len = 0;
    char *buf = load_input(ctx, file, &len);
    if (!buf) return 1;
    char *lines[256];
    int n = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line && n < 256; line = strtok_r(NULL, "\n", &save)) {
        lines[n++] = line;
    }
    qsort(lines, (size_t)n, sizeof(char *), cmp_lines);
    for (int k = 0; k < n; k++) {
        shell_ctx_printf(ctx, "%s\n", lines[rev ? n - 1 - k : k]);
    }
    free(buf);
    return 0;
}

static int cmd_uniq(shell_ctx_t *ctx, int argc, char **argv)
{
    bool count = false;
    int i = 1;
    if (i < argc && strcmp(argv[i], "-c") == 0) {
        count = true;
        i++;
    }
    const char *file = (i < argc) ? argv[i] : NULL;
    size_t len = 0;
    char *buf = load_input(ctx, file, &len);
    if (!buf) return 1;
    char prev[512] = "";
    int cnt = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strcmp(line, prev) == 0) {
            cnt++;
        } else {
            if (cnt > 0) {
                if (count) shell_ctx_printf(ctx, "%7d %s\n", cnt, prev);
                else shell_ctx_printf(ctx, "%s\n", prev);
            }
            strlcpy(prev, line, sizeof(prev));
            cnt = 1;
        }
    }
    if (cnt > 0) {
        if (count) shell_ctx_printf(ctx, "%7d %s\n", cnt, prev);
        else shell_ctx_printf(ctx, "%s\n", prev);
    }
    free(buf);
    return 0;
}

static int cmd_cut(shell_ctx_t *ctx, int argc, char **argv)
{
    char delim = '\t';
    const char *fields = NULL;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) delim = argv[++i][0];
        else if (strncmp(argv[i], "-d", 2) == 0 && argv[i][2]) delim = argv[i][2];
        else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) fields = argv[++i];
        else if (strncmp(argv[i], "-f", 2) == 0 && argv[i][2]) fields = argv[i] + 2;
    }
    if (!fields) {
        shell_ctx_puts(ctx, "usage: cut -d <delim> -f <list> [file]\n");
        return 1;
    }
    const char *file = (i < argc) ? argv[i] : NULL;
    size_t len = 0;
    char *buf = load_input(ctx, file, &len);
    if (!buf) return 1;
    int want[16];
    int nw = 0;
    char fbuf[64];
    strlcpy(fbuf, fields, sizeof(fbuf));
    char *sv = NULL;
    for (char *tok = strtok_r(fbuf, ",", &sv); tok && nw < 16; tok = strtok_r(NULL, ",", &sv)) {
        want[nw++] = atoi(tok);
    }
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        int idx = 1;
        char *p = line;
        bool first = true;
        while (p) {
            char *sep = strchr(p, delim);
            char saved = 0;
            if (sep) {
                saved = *sep;
                *sep = 0;
            }
            for (int k = 0; k < nw; k++) {
                if (want[k] == idx) {
                    shell_ctx_printf(ctx, "%s%s", first ? "" : " ", p);
                    first = false;
                }
            }
            if (!sep) break;
            *sep = saved;
            p = sep + 1;
            idx++;
        }
        shell_ctx_puts(ctx, "\n");
    }
    free(buf);
    return 0;
}

/* ---- system / network / http ---- */

static int cmd_date(shell_ctx_t *ctx, int argc, char **argv)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (argc > 1 && argv[1][0] == '+') {
        char buf[128];
        strftime(buf, sizeof(buf), argv[1] + 1, &tm);
        shell_ctx_printf(ctx, "%s\n", buf);
    } else {
        char buf[64];
        strftime(buf, sizeof(buf), "%a %b %e %H:%M:%S %Z %Y", &tm);
        shell_ctx_printf(ctx, "%s\n", buf);
    }
    return 0;
}

static int cmd_whoami(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_ctx_printf(ctx, "%s\n", ctx->username ? ctx->username : "admin");
    return 0;
}

static int cmd_id(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const char *u = ctx->username ? ctx->username : "admin";
    bool admin = (ctx->role == SHELL_ROLE_ADMIN);
    shell_ctx_printf(ctx, "uid=%d(%s) gid=%d(%s) groups=%d(%s)%s\n", admin ? 0 : 1000, u,
                     admin ? 0 : 1000, u, admin ? 0 : 1000, u, admin ? ",0(root)" : "");
    return 0;
}

static int cmd_hostname(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc > 1 && argv[1][0] != '-') {
        nvs_handle_t h;
        if (nvs_open("sys", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, "hostname", argv[1]);
            nvs_commit(h);
            nvs_close(h);
            return 0;
        }
    }
    char host[32] = "esp32s3";
    nvs_handle_t h;
    if (nvs_open("sys", NVS_READONLY, &h) == ESP_OK) {
        size_t l = sizeof(host);
        if (nvs_get_str(h, "hostname", host, &l) != ESP_OK) strlcpy(host, "esp32s3", sizeof(host));
        nvs_close(h);
    }
    shell_ctx_printf(ctx, "%s\n", host);
    return 0;
}

static int cmd_env(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const char *names[] = {"USER", "LOGNAME", "HOME", "PWD", "LANG", "PATH", "SHELL", "TERM"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char val[128];
        if (shell_env_lookup(ctx, names[i], val, sizeof(val))) {
            shell_ctx_printf(ctx, "%s=%s\n", names[i], val);
        }
    }
    for (int i = 0; i < ctx->env_count; i++) {
        bool dup = false;
        for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
            if (strcmp(ctx->env_names[i], names[k]) == 0) dup = true;
        }
        if (!dup) shell_ctx_printf(ctx, "%s=%s\n", ctx->env_names[i], ctx->env_vals[i]);
    }
    return 0;
}

static int cmd_unset(shell_ctx_t *ctx, int argc, char **argv)
{
    for (int i = 1; i < argc; i++) shell_env_unset(ctx, argv[i]);
    return 0;
}

static int cmd_which(shell_ctx_t *ctx, int argc, char **argv)
{
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        const shell_cmd_t *c = shell_find(argv[i]);
        if (c) {
            shell_ctx_printf(ctx, "/usr/bin/%s\n", c->name);
        } else {
            shell_ctx_printf(ctx, "%s: not found\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}

static int cmd_nslookup(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: nslookup <host>\n");
        return 1;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    int err = getaddrinfo(argv[1], NULL, &hints, &res);
    if (err != 0 || !res) {
        shell_ctx_printf(ctx, "nslookup: can't resolve '%s'\n", argv[1]);
        return 1;
    }
    int rc = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        struct sockaddr_in *sin = (struct sockaddr_in *)ai->ai_addr;
        char ip[32];
        inet_ntoa_r(sin->sin_addr, ip, sizeof(ip));
        shell_ctx_printf(ctx, "Name:    %s\nAddress: %s\n", argv[1], ip);
    }
    freeaddrinfo(res);
    return rc;
}

static int http_download(shell_ctx_t *ctx, const char *url, const char *outpath, bool print_body)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 20000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        shell_ctx_puts(ctx, "http: init failed\n");
        return 1;
    }
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        shell_ctx_printf(ctx, "http: connect failed: %s\n", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return 1;
    }
    int content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status >= 400) {
        shell_ctx_printf(ctx, "http: status %d\n", status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return 1;
    }
    FILE *f = NULL;
    char rp[SHELL_PATH_MAX];
    if (outpath) {
        shell_resolve_path(ctx, outpath, rp, sizeof(rp));
        f = fopen(rp, "wb");
        if (!f) {
            shell_ctx_printf(ctx, "http: cannot open '%s'\n", rp);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return 1;
        }
    }
    char buf[1024];
    size_t total = 0;
    int n;
    while ((n = esp_http_client_read(client, buf, sizeof(buf))) > 0) {
        total += (size_t)n;
        if (f) fwrite(buf, 1, (size_t)n, f);
        else if (print_body) ctx->write(ctx, buf, (size_t)n);
        if (total > 2 * 1024 * 1024) break;
    }
    if (f) {
        fclose(f);
        shell_ctx_printf(ctx, "saved %s (%u bytes)\n", rp, (unsigned)total);
    } else if (print_body) {
        shell_ctx_puts(ctx, "\n");
    }
    (void)content_len;
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return 0;
}

static int cmd_wget(shell_ctx_t *ctx, int argc, char **argv)
{
    const char *url = NULL;
    const char *out = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-O") == 0 && i + 1 < argc) out = argv[++i];
        else if (argv[i][0] != '-') url = argv[i];
    }
    if (!url) {
        shell_ctx_puts(ctx, "usage: wget [-O file] <url>\n");
        return 1;
    }
    if (!out) {
        const char *slash = strrchr(url, '/');
        out = (slash && slash[1]) ? slash + 1 : "index.html";
    }
    return http_download(ctx, url, out, false);
}

static int cmd_curl(shell_ctx_t *ctx, int argc, char **argv)
{
    const char *url = NULL;
    const char *out = NULL;
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "-O") == 0) && i + 1 < argc) out = argv[++i];
        else if (argv[i][0] != '-') url = argv[i];
    }
    if (!url) {
        shell_ctx_puts(ctx, "usage: curl [-o file] <url>\n");
        return 1;
    }
    return http_download(ctx, url, out, out == NULL);
}

static int cmd_service_alias(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 3) {
        shell_ctx_puts(ctx, "usage: service <name> <start|stop|restart|status|enable|disable>\n");
        return 1;
    }
    char *nargv[4] = {"svc", argv[2], argv[1], NULL};
    return cmd_svc(ctx, 3, nargv);
}

static int cmd_systemctl_alias(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 3) {
        shell_ctx_puts(ctx, "usage: systemctl <start|stop|restart|status|enable|disable> <service>\n");
        return 1;
    }
    char *nargv[4] = {"svc", argv[1], argv[2], NULL};
    return cmd_svc(ctx, 3, nargv);
}

static int cmd_shutdown_alias(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return cmd_reboot(ctx, 0, NULL);
}

static int cmd_journal_alias(shell_ctx_t *ctx, int argc, char **argv)
{
    return cmd_dmesg(ctx, argc, argv);
}

static int cmd_pstree(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    static TaskStatus_t tasks[32];
    UBaseType_t n = uxTaskGetSystemState(tasks, 32, NULL);
    shell_ctx_puts(ctx, "init\n");
    for (UBaseType_t i = 0; i < n; i++) {
        shell_ctx_printf(ctx, "  `- %s\n", tasks[i].pcTaskName);
    }
    return 0;
}

static int cmd_uname(shell_ctx_t *ctx, int argc, char **argv);
static int cmd_ip(shell_ctx_t *ctx, int argc, char **argv);

static int cmd_top(shell_ctx_t *ctx, int argc, char **argv);
static int cmd_sleep(shell_ctx_t *ctx, int argc, char **argv);
static int cmd_export(shell_ctx_t *ctx, int argc, char **argv);
static int cmd_getconf(shell_ctx_t *ctx, int argc, char **argv);
static int cmd_ss(shell_ctx_t *ctx, int argc, char **argv);
static int cmd_netstat(shell_ctx_t *ctx, int argc, char **argv);

static const shell_cmd_t s_cmds[] = {
    {"help", "list commands", "", cmd_help},
    {"version", "show firmware and hardware version", "", cmd_version},
    {"ps", "list FreeRTOS tasks", "", cmd_ps},
    {"reboot", "reboot the device", "", cmd_reboot, SHELL_ROLE_ADMIN},
    {"uptime", "show uptime and load average", "", cmd_uptime},
    {"free", "show memory usage (Linux format)", "", cmd_free_linux},
    {"loglevel", "get/set log level 0..5", "[level]", cmd_loglevel, SHELL_ROLE_ADMIN},
    {"dmesg", "show recent log buffer (8KB ring)", "[-c]", cmd_dmesg},
    {"time", "show local time and NTP sync status", "", cmd_time},
    {"wifi", "WiFi status/scan/connect/disconnect/ap", "<subcmd>", cmd_wifi},
    {"ping", "ICMP ping", "<host> [count]", cmd_ping},
    {"gpio", "GPIO get/set/mode", "<subcmd> <pin> ...", cmd_gpio},
    {"i2c", "I2C scan/read/write", "<subcmd> ...", cmd_i2c},
    {"ls", "list directory (default: current dir)", "[path]", cmd_ls},
    {"cd", "change current directory", "[dir]", cmd_cd},
    {"pwd", "print working directory", "", cmd_pwd},
    {"echo", "print text", "<text...>", cmd_echo},
    {"uname", "print system information", "[-a|-s|-n|-r|-v|-m]", cmd_uname},
    {"ip", "network interfaces (ip addr)", "[addr]", cmd_ip},
    {"sleep", "delay for N seconds", "<seconds>", cmd_sleep},
    {"top", "snapshot of CPU/memory and tasks (top-style)", "", cmd_top},
    {"export", "set environment variables (no-op)", "[name=value...]", cmd_export},
    {"getconf", "system configuration (LONG_BIT)", "<name>", cmd_getconf},
    {"ss", "socket statistics", "[options]", cmd_ss},
    {"netstat", "network connections", "[options]", cmd_netstat},
    {"clear", "clear terminal screen", "", cmd_clear},
    {"cat", "print file contents", "<file>", cmd_cat},
    {"write", "write text to a file", "<file> <text>", cmd_write, SHELL_ROLE_ADMIN},
    {"rm", "remove file or empty directory", "<path>", cmd_rm, SHELL_ROLE_ADMIN},
    {"mkdir", "create directory", "<dir>", cmd_mkdir, SHELL_ROLE_ADMIN},
    {"mv", "rename file or directory", "<src> <dst>", cmd_mv, SHELL_ROLE_ADMIN},
    {"df", "show LittleFS usage", "", cmd_df},
    {"nvs", "NVS get/set/erase", "<subcmd> ...", cmd_nvs, SHELL_ROLE_ADMIN},
    {"svc", "service manager", "<subcmd> ...", cmd_svc, SHELL_ROLE_ADMIN},
    {"passwd", "change current user password", "<new-password>", cmd_passwd},
    {"ssh", "SSH server info/port", "<status|fingerprint|port>", cmd_ssh, SHELL_ROLE_ADMIN},
    {"ota", "OTA update from URL", "<url|status>", cmd_ota, SHELL_ROLE_ADMIN},
    {"cp", "copy files/directories", "[-r] <src> <dst>", cmd_cp, SHELL_ROLE_ADMIN},
    {"touch", "create empty file / update timestamp", "<file>...", cmd_touch, SHELL_ROLE_ADMIN},
    {"stat", "display file status", "<file>", cmd_stat},
    {"du", "estimate file space usage", "[-sh] [path]", cmd_du},
    {"find", "search for files", "[path] [-name pat] [-type f|d]", cmd_find},
    {"tree", "list directories as a tree", "[path]", cmd_tree},
    {"basename", "strip directory from filename", "<path>", cmd_basename},
    {"dirname", "strip last component from path", "<path>", cmd_dirname},
    {"realpath", "resolve path", "<path>", cmd_realpath},
    {"grep", "search text", "[-invc] <pattern> [file...]", cmd_grep},
    {"head", "first lines of file", "[-n N] [file]", cmd_head},
    {"tail", "last lines of file", "[-n N] [file]", cmd_tail},
    {"wc", "count lines/words/bytes", "[-lwc] [file]", cmd_wc},
    {"sort", "sort lines", "[-r] [file]", cmd_sort},
    {"uniq", "remove duplicate lines", "[-c] [file]", cmd_uniq},
    {"cut", "select fields per line", "-d <delim> -f <list> [file]", cmd_cut},
    {"less", "view file", "<file>", cmd_cat},
    {"more", "view file", "<file>", cmd_cat},
    {"date", "print date/time", "[+format]", cmd_date},
    {"whoami", "print current user", "", cmd_whoami},
    {"id", "print user/group ids", "", cmd_id},
    {"hostname", "get/set hostname", "[name]", cmd_hostname},
    {"env", "print environment", "", cmd_env},
    {"unset", "remove environment variable", "<name>...", cmd_unset},
    {"which", "locate a command", "<cmd>...", cmd_which},
    {"type", "describe a command", "<cmd>...", cmd_which},
    {"nslookup", "DNS lookup", "<host>", cmd_nslookup},
    {"dig", "DNS lookup", "<host>", cmd_nslookup},
    {"wget", "download a file over HTTP", "[-O file] <url>", cmd_wget},
    {"curl", "fetch a URL", "[-o file] <url>", cmd_curl},
    {"service", "manage service", "<name> <action>", cmd_service_alias, SHELL_ROLE_ADMIN},
    {"systemctl", "manage service", "<action> <name>", cmd_systemctl_alias, SHELL_ROLE_ADMIN},
    {"poweroff", "power off device", "", cmd_shutdown_alias, SHELL_ROLE_ADMIN},
    {"shutdown", "reboot device", "", cmd_shutdown_alias, SHELL_ROLE_ADMIN},
    {"ifconfig", "network interfaces", "", cmd_ip},
    {"journalctl", "show system log", "[-c]", cmd_journal_alias},
    {"pstree", "show task tree", "", cmd_pstree},
};


static int cmd_uname(shell_ctx_t *ctx, int argc, char **argv)
{
    const char *flag = argc > 1 ? argv[1] : "-s";
    if (strcmp(flag, "-a") == 0 || strcmp(flag, "--all") == 0) {
        shell_ctx_puts(ctx, "Linux esp32s3 5.5.7 #1 SMP ESP-IDF xtensa GNU/Linux\n");
    } else if (strcmp(flag, "-n") == 0 || strcmp(flag, "--nodename") == 0) {
        shell_ctx_puts(ctx, "esp32s3\n");
    } else if (strcmp(flag, "-r") == 0 || strcmp(flag, "--kernel-release") == 0) {
        shell_ctx_puts(ctx, "5.5.7\n");
    } else if (strcmp(flag, "-v") == 0 || strcmp(flag, "--kernel-version") == 0) {
        shell_ctx_puts(ctx, "#1 SMP ESP-IDF\n");
    } else if (strcmp(flag, "-m") == 0 || strcmp(flag, "--machine") == 0 ||
               strcmp(flag, "-p") == 0) {
        shell_ctx_puts(ctx, "xtensa\n");
    } else if (strcmp(flag, "-o") == 0) {
        shell_ctx_puts(ctx, "GNU/Linux\n");
    } else {
        shell_ctx_puts(ctx, "Linux\n");
    }
    return 0;
}

static int cmd_ip(shell_ctx_t *ctx, int argc, char **argv)
{
    char ip[32] = "";
    netcfg_get_ip(ip, sizeof(ip));
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    shell_ctx_printf(ctx,
                     "1: lo: <LOOPBACK,UP,LOWER_UP> mtu 1500 qdisc noop state UNKNOWN\n"
                     "    link/loopback 00:00:00:00:00:00 brd 00:00:00:00:00:00\n"
                     "    inet 127.0.0.1/8 scope host lo\n"
                     "2: wlan0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 qdisc mq state %s\n"
                     "    link/ether %02x:%02x:%02x:%02x:%02x:%02x brd ff:ff:ff:ff:ff:ff\n"
                     "    inet %s/24 brd 192.168.1.255 scope global wlan0\n",
                     netcfg_is_connected() ? "UP" : "DOWN", mac[0], mac[1], mac[2], mac[3], mac[4],
                     mac[5], ip[0] ? ip : "0.0.0.0");
    return 0;
}

void register_commands(void)
{
    shell_register_many(s_cmds, sizeof(s_cmds) / sizeof(s_cmds[0]));
    monitor_init_hooks();
}
