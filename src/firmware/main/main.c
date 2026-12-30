#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/stat.h>
#include <time.h>

#include "appstore.h"
#include "commands.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "logring.h"
#include "netmqtt.h"
#include "nvs_flash.h"
#include "shell.h"
#include "ssh_server.h"
#include "svc.h"
#include "web_server.h"
#include "wifi_manager.h"
#include "wasmrt.h"

static const char *TAG = "main";

static bool s_ntpd_running;

static esp_err_t ntpd_start(void)
{
    if (s_ntpd_running) {
        return ESP_OK;
    }
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "pool.ntp.org");
    esp_sntp_init();
    s_ntpd_running = true;
    return ESP_OK;
}

static esp_err_t ntpd_stop(void)
{
    if (!s_ntpd_running) {
        return ESP_OK;
    }
    esp_sntp_stop();
    s_ntpd_running = false;
    return ESP_OK;
}

static bool ntpd_running(void)
{
    return s_ntpd_running;
}

static void mount_fs(const char *base, const char *label)
{
    esp_vfs_littlefs_conf_t conf = {
        .base_path = base,
        .partition_label = label,
        .format_if_mount_failed = true,
        .dont_mount = false,
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount %s (%s) failed: %s", base, label, esp_err_to_name(err));
        return;
    }
    size_t total = 0, used = 0;
    if (esp_littlefs_info(label, &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "%s mounted (%s): %u/%u KB used", base, label, (unsigned)(used / 1024),
                 (unsigned)(total / 1024));
    } else {
        ESP_LOGI(TAG, "%s mounted (%s)", base, label);
    }
}

void app_main(void)
{
    logring_init();
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    setenv("TZ", "CST-8", 1);
    tzset();

    ESP_LOGI(TAG, "esp32s3-platform booting, free heap=%u", (unsigned)esp_get_free_heap_size());

    mount_fs("/storage", "storage");
    mount_fs("/apps", "apps");
    mkdir("/storage/tmp", 0755);
    mkdir("/storage/home", 0755);
    mkdir("/storage/home/admin", 0755);
    mkdir("/storage/tmp", 0755);
    mkdir("/storage/home", 0755);
    mkdir("/storage/home/admin", 0755);

    netcfg_init();
    web_init();
    ssh_init();
    appstore_init();
    wasmrt_init();
    netmqtt_init();

    static const svc_desc_t ntpd = {
        .name = "ntpd",
        .desc = "SNTP time sync",
        .start = ntpd_start,
        .stop = ntpd_stop,
        .is_running = ntpd_running,
        .default_enabled = true,
        .order = 30,
    };
    svc_register(&ntpd);

    register_commands();

    svc_boot_start();
    netmqtt_start();

    shell_serial_start();

    ESP_LOGI(TAG, "boot done, free heap=%u, largest internal=%u", (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}
