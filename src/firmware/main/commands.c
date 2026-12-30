#include "commands.h"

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
    (void)argc;
    (void)argv;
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
            cfg.mode = GPIO_MODE_OUTPUT;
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

static void ls_long_line(shell_ctx_t *ctx, const char *name, const struct stat *st, bool ok,
                         bool full_time)
{
    bool is_dir = ok && S_ISDIR(st->st_mode);
    const char *perms = !ok ? "?---------" : (is_dir ? "drwxr-xr-x" : "-rw-r--r--");
    long size = is_dir ? 4096 : (ok ? (long)st->st_size : 0);
    char line[320];
    char tbuf[48];
    time_t t = ok ? st->st_mtime : 0;
    struct tm tmv;
    localtime_r(&t, &tmv);
    if (full_time) {
        strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tmv);
        snprintf(line, sizeof(line), "%s %d root root %ld %s.000000000 +0800 %s\n", perms, is_dir ? 2 : 1, size,
                 tbuf, name);
    } else {
        strftime(tbuf, sizeof(tbuf), "%b %e %H:%M", &tmv);
        snprintf(line, sizeof(line), "%s %d root root %ld %s %s\n", perms, is_dir ? 2 : 1, size, tbuf, name);
    }
    shell_ctx_puts(ctx, line);
}

static int cmd_ls(shell_ctx_t *ctx, int argc, char **argv)
{
    bool long_fmt = false, show_all = false, full_time = false;
    const char *arg_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            if (argv[i][1] == '-') {
                /* accept common GNU long options used by clients (FinalShell etc.) */
                if (strcmp(argv[i], "--full-time") == 0) {
                    full_time = true;
                    long_fmt = true;
                } else if (strcmp(argv[i], "--all") == 0) {
                    show_all = true;
                } else if (strcmp(argv[i], "--human-readable") == 0) {
                    /* ignore */
                } else if (strncmp(argv[i], "--color", 7) == 0 ||
                           strncmp(argv[i], "--time-style", 12) == 0 ||
                           strncmp(argv[i], "--quoting-style", 15) == 0 ||
                           strncmp(argv[i], "--sort", 6) == 0 ||
                           strcmp(argv[i], "--group-directories-first") == 0) {
                    /* ignore */
                } else {
                    /* be permissive for unknown long options */
                }
                continue;
            }
            for (char *p = argv[i] + 1; *p; p++) {
                if (*p == 'l') {
                    long_fmt = true;
                } else if (*p == 'a' || *p == 'A') {
                    show_all = true;
                } else if (*p == 'h' || *p == 'F' || *p == '1') {
                    /* ignore */
                } else {
                    shell_ctx_printf(ctx, "ls: invalid option -- '%c'\n", *p);
                    return 1;
                }
            }
        } else {
            arg_path = argv[i];
        }
    }
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, arg_path ? arg_path : "", path, sizeof(path));
    if (strstr(path, "/proc/") != NULL && strchr(path, '*') != NULL) {
        /* glob expressions used by remote monitors: report empty */
        return 0;
    }
    if (strcmp(path, "/") == 0) {
        if (long_fmt) {
            struct stat st;
            memset(&st, 0, sizeof(st));
            st.st_mode = S_IFDIR | 0755;
            time_t now = time(NULL);
            st.st_mtime = now;
            shell_ctx_puts(ctx, "total 0\n");
            if (show_all) {
                ls_long_line(ctx, ".", &st, true, full_time);
                ls_long_line(ctx, "..", &st, true, full_time);
            }
            ls_long_line(ctx, "apps", &st, true, full_time);
            ls_long_line(ctx, "storage", &st, true, full_time);
        } else {
            if (show_all) {
                shell_ctx_puts(ctx, ".  ..  ");
            }
            shell_ctx_puts(ctx, "apps  storage\n");
        }
        return 0;
    }
    DIR *d = opendir(path);
    if (!d) {
        shell_ctx_printf(ctx, "ls: cannot open '%s': errno %d\n", path, errno);
        return 1;
    }
    struct dirent *e;
    bool first = true;
    if (long_fmt) {
        shell_ctx_puts(ctx, "total 0\n");
    }
    if (show_all) {
        struct stat dst;
        bool dok = (stat(path, &dst) == 0);
        if (!dok) {
            memset(&dst, 0, sizeof(dst));
            dst.st_mode = S_IFDIR | 0755;
        }
        if (long_fmt) {
            ls_long_line(ctx, ".", &dst, true, full_time);
            ls_long_line(ctx, "..", &dst, true, full_time);
        } else {
            shell_ctx_puts(ctx, ".  ..  ");
            first = false;
        }
    }
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        if (!show_all && e->d_name[0] == '.') {
            continue;
        }
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        struct stat st;
        bool ok = (stat(full, &st) == 0);
        if (long_fmt) {
            ls_long_line(ctx, e->d_name, &st, ok, full_time);
        } else {
            shell_ctx_printf(ctx, "%s%s", first ? "" : "  ", e->d_name);
        }
        first = false;
    }
    closedir(d);
    if (!long_fmt && !first) {
        shell_ctx_puts(ctx, "\n");
    }
    return 0;
}

static int cmd_cat(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: cat <file>\n");
        return 1;
    }
    if (strcmp(argv[1], "/etc/passwd") == 0) {
        shell_ctx_puts(ctx, "root:x:0:0:root:/root:/bin/sh\nadmin:x:1000:1000:admin:/:/bin/sh\n");
        return 0;
    }
    if (strcmp(argv[1], "/etc/issue") == 0 || strcmp(argv[1], "/etc/system-release") == 0 ||
        strcmp(argv[1], "/etc/redhat-release") == 0) {
        shell_ctx_puts(ctx, "Debian GNU/Linux 13 (trixie)\n");
        return 0;
    }
    if (strcmp(argv[1], "/etc/os-release") == 0) {
        shell_ctx_puts(ctx,
                       "PRETTY_NAME=\"Debian GNU/Linux 13 (trixie)\"\n"
                       "NAME=\"Debian GNU/Linux\"\nVERSION_ID=\"13\"\nID=debian\n");
        return 0;
    }
    if (strcmp(argv[1], "/proc/stat") == 0) {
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
        return 0;
    }
    if (strcmp(argv[1], "/proc/meminfo") == 0) {
        uint64_t tk, uk, fk;
        monitor_mem_kb(&tk, &uk, &fk);
        shell_ctx_printf(ctx,
                         "MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\n"
                         "Buffers:               0 kB\nCached:                0 kB\n"
                         "SwapCached:            0 kB\nSwapTotal:             0 kB\nSwapFree:              0 kB\n",
                         (unsigned long long)tk, (unsigned long long)fk, (unsigned long long)fk);
        return 0;
    }
    if (strcmp(argv[1], "/proc/cpuinfo") == 0) {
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
        return 0;
    }
    if (strcmp(argv[1], "/proc/net/dev") == 0) {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        (void)mac;
        shell_ctx_puts(ctx,
                       "Inter-|   Receive                                                |  Transmit\n"
                       " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
                       "    lo:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n"
                       " wlan0:       0       0    0    0    0     0          0         0        0       0    0    0    0     0       0          0\n");
        return 0;
    }
    if (strcmp(argv[1], "/proc/net/tcp") == 0 || strcmp(argv[1], "/proc/net/tcp6") == 0) {
        shell_ctx_puts(ctx, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
        return 0;
    }
    if (strcmp(argv[1], "/proc/net/udp") == 0 || strcmp(argv[1], "/proc/loadavg") == 0) {
        if (strcmp(argv[1], "/proc/loadavg") == 0) {
            float load = monitor_load();
            shell_ctx_printf(ctx, "%.2f %.2f %.2f 1/64 %u\n", load, load, load,
                             (unsigned)uxTaskGetNumberOfTasks());
            return 0;
        }
        shell_ctx_puts(ctx, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
        return 0;
    }
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, argv[1], path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) {
        shell_ctx_printf(ctx, "cat: cannot open '%s'\n", path);
        return 1;
    }
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (ctx->write) {
            ctx->write(ctx, buf, n);
        }
    }
    fclose(f);
    return 0;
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

static int cmd_cd(shell_ctx_t *ctx, int argc, char **argv)
{
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, argc > 1 ? argv[1] : "/", path, sizeof(path));
    if (strcmp(path, "/") != 0) {
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            shell_ctx_printf(ctx, "cd: no such directory: %s\n", path);
            return 1;
        }
    }
    strlcpy(ctx->cwd, path, sizeof(ctx->cwd));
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
    for (int i = 1; i < argc; i++) {
        shell_ctx_printf(ctx, "%s%s", i > 1 ? " " : "", argv[i]);
    }
    shell_ctx_puts(ctx, "\n");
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
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: rm <file>\n");
        return 1;
    }
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, argv[1], path, sizeof(path));
    if (strcmp(path, "/") == 0 || strcmp(path, "/storage") == 0 || strcmp(path, "/apps") == 0) {
        shell_ctx_puts(ctx, "rm: refusing to remove a system directory\n");
        return 1;
    }
    int r = unlink(path);
    if (r != 0) {
        r = rmdir(path);
    }
    if (r != 0) {
        shell_ctx_printf(ctx, "rm: %s: errno %d\n", path, errno);
        return 1;
    }
    return 0;
}

static int cmd_mkdir(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2) {
        shell_ctx_puts(ctx, "usage: mkdir <dir>\n");
        return 1;
    }
    char path[SHELL_PATH_MAX];
    shell_resolve_path(ctx, argv[1], path, sizeof(path));
    if (mkdir(path, 0755) != 0) {
        shell_ctx_printf(ctx, "mkdir: %s: errno %d\n", path, errno);
        return 1;
    }
    return 0;
}

static int cmd_df(shell_ctx_t *ctx, int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const char *labels[] = {"storage", "apps"};
    const char *paths[] = {"/storage", "/apps"};
    shell_ctx_puts(ctx, "Filesystem     1K-blocks    Used Available Use% Mounted on\n");
    for (int i = 0; i < 2; i++) {
        size_t total = 0, used = 0;
        esp_err_t err = esp_littlefs_info(labels[i], &total, &used);
        if (err == ESP_OK) {
            unsigned tk = (unsigned)(total / 1024);
            unsigned uk = (unsigned)(used / 1024);
            unsigned ak = tk > uk ? tk - uk : 0;
            unsigned pct = tk ? (uk * 100 + tk - 1) / tk : 0;
            shell_ctx_printf(ctx, "%-14s %8u %7u %9u %3u%% %s\n", labels[i], tk, uk, ak, pct, paths[i]);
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
    (void)ctx;
    (void)argc;
    (void)argv;
    return 0; /* accept export VAR=VAL prefixes used by remote shells/clients */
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
