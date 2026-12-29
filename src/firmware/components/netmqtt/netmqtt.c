#include "netmqtt.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "shell.h"

static const char *TAG = "netmqtt";
#define MQTT_NS "mqtt"

static esp_mqtt_client_handle_t s_client;
static volatile bool s_connected;
static char s_uri[128];
static char s_user[40];
static char s_pass[40];

static void load_cfg(void)
{
    s_uri[0] = s_user[0] = s_pass[0] = 0;
    nvs_handle_t h;
    if (nvs_open(MQTT_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_uri);
        nvs_get_str(h, "uri", s_uri, &len);
        len = sizeof(s_user);
        nvs_get_str(h, "user", s_user, &len);
        len = sizeof(s_pass);
        nvs_get_str(h, "pass", s_pass, &len);
        nvs_close(h);
    }
}

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == MQTT_EVENT_CONNECTED) {
        s_connected = true;
        ESP_LOGI(TAG, "connected to broker");
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        s_connected = false;
        ESP_LOGW(TAG, "disconnected from broker");
    } else if (id == MQTT_EVENT_ERROR) {
        ESP_LOGW(TAG, "mqtt error");
    }
}

static void stop_client(void)
{
    if (s_client) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    s_connected = false;
}

static esp_err_t start_client(void)
{
    stop_client();
    if (!s_uri[0]) return ESP_ERR_INVALID_STATE;
    esp_mqtt_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.broker.address.uri = s_uri;
    cfg.credentials.client_id = "esp32s3-platform";
    if (s_user[0]) cfg.credentials.username = s_user;
    if (s_pass[0]) cfg.credentials.authentication.password = s_pass;
    cfg.session.keepalive = 30;
    cfg.session.disable_clean_session = false;
    cfg.network.reconnect_timeout_ms = 2000;
    cfg.network.timeout_ms = 8000;
    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) return ESP_FAIL;
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event, NULL);
    esp_err_t err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "client start failed: %s", esp_err_to_name(err));
        stop_client();
        return err;
    }
    ESP_LOGI(TAG, "client started: %s", s_uri);
    return ESP_OK;
}

esp_err_t netmqtt_set_config(const char *uri, const char *user, const char *pass)
{
    if (!uri || (strncmp(uri, "mqtt://", 7) != 0 && strncmp(uri, "mqtts://", 8) != 0 &&
                 strncmp(uri, "ws://", 5) != 0 && strncmp(uri, "wss://", 6) != 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(MQTT_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_str(h, "uri", uri);
    nvs_set_str(h, "user", user ? user : "");
    nvs_set_str(h, "pass", pass ? pass : "");
    nvs_commit(h);
    nvs_close(h);
    strlcpy(s_uri, uri, sizeof(s_uri));
    strlcpy(s_user, user ? user : "", sizeof(s_user));
    strlcpy(s_pass, pass ? pass : "", sizeof(s_pass));
    return start_client();
}

void netmqtt_get_config(char *uri, size_t uri_cap)
{
    strlcpy(uri, s_uri, uri_cap);
}

bool netmqtt_is_connected(void)
{
    return s_connected;
}

int netmqtt_publish(const char *topic, const char *data, int len)
{
    if (!s_client || !s_uri[0]) return -1;
    if (!s_connected) return -2;
    int id = esp_mqtt_client_publish(s_client, topic, data, len, 0, 0);
    return id < 0 ? -3 : id;
}

static int cmd_mqtt(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        shell_ctx_printf(ctx, "broker: %s\n", s_uri[0] ? s_uri : "(not configured)");
        shell_ctx_printf(ctx, "state: %s\n", s_connected ? "connected" : (s_uri[0] ? "connecting/offline" : "-"));
        return 0;
    }
    if (strcmp(argv[1], "set") == 0 && argc >= 3) {
        const char *user = argc > 3 ? argv[3] : "";
        const char *pass = argc > 4 ? argv[4] : "";
        esp_err_t err = netmqtt_set_config(argv[2], user, pass);
        if (err != ESP_OK) {
            shell_ctx_printf(ctx, "mqtt set failed: %s\n", esp_err_to_name(err));
            return 1;
        }
        shell_ctx_printf(ctx, "mqtt broker saved: %s\n", argv[2]);
        return 0;
    }
    if (strcmp(argv[1], "pub") == 0 && argc >= 4) {
        int id = netmqtt_publish(argv[2], argv[3], (int)strlen(argv[3]));
        if (id < 0) {
            shell_ctx_printf(ctx, "publish failed: %s\n",
                             id == -1 ? "broker not configured" : (id == -2 ? "not connected" : "error"));
            return 1;
        }
        shell_ctx_printf(ctx, "published (msg id %d)\n", id);
        return 0;
    }
    shell_ctx_puts(ctx, "usage: mqtt status | set <uri> [user] [pass] | pub <topic> <payload>\n");
    return 1;
}

static const shell_cmd_t s_mqtt_cmd = {
    .name = "mqtt",
    .help = "MQTT bridge client (status/set/pub)",
    .hint = "<status|set|pub>",
    .fn = cmd_mqtt,
    .min_role = SHELL_ROLE_ADMIN,
};

esp_err_t netmqtt_start(void)
{
    if (s_uri[0] && !s_client) {
        return start_client();
    }
    return ESP_OK;
}

esp_err_t netmqtt_init(void)
{
    static bool registered;
    if (!registered) {
        registered = true;
        shell_register(&s_mqtt_cmd);
    }
    load_cfg();
    return ESP_OK;
}
