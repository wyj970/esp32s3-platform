/* Sample WASM app for esp32s3-platform (freestanding wasm32).
 * Uses host API imports from module "env"; entry: app_main().
 */
typedef unsigned int u32;
typedef int i32;

__attribute__((import_module("env"), import_name("host_log"))) i32 host_log(const char *p, i32 len);
__attribute__((import_module("env"), import_name("host_gpio_mode"))) i32 host_gpio_mode(i32 pin, i32 mode);
__attribute__((import_module("env"), import_name("host_gpio_set"))) i32 host_gpio_set(i32 pin, i32 level);
__attribute__((import_module("env"), import_name("host_gpio_get"))) i32 host_gpio_get(i32 pin);
__attribute__((import_module("env"), import_name("host_delay_ms"))) i32 host_delay_ms(i32 ms);
__attribute__((import_module("env"), import_name("host_uptime_ms"))) i32 host_uptime_ms(void);
__attribute__((import_module("env"), import_name("host_http_get")))
i32 host_http_get(const char *url, i32 url_len, char *out, i32 out_max);
__attribute__((import_module("env"), import_name("host_kv_get"))) i32 host_kv_get(const char *k, i32 klen, char *out, i32 out_max);
__attribute__((import_module("env"), import_name("host_kv_set"))) i32 host_kv_set(const char *k, i32 klen, const char *v, i32 vlen);
__attribute__((import_module("env"), import_name("host_i2c_read"))) i32 host_i2c_read(i32 addr, i32 reg, char *out, i32 len);
__attribute__((import_module("env"), import_name("host_mqtt_publish")))
i32 host_mqtt_publish(const char *topic, i32 topic_len, const char *data, i32 data_len);

static i32 slen(const char *s)
{
    i32 n = 0;
    while (s[n]) n++;
    return n;
}

static void log(const char *s)
{
    host_log(s, slen(s));
}

static void append_str(char *b, i32 *p, const char *s)
{
    while (*s && *p < 200) b[(*p)++] = *s++;
    b[*p] = 0;
}

static void append_uint(char *b, i32 *p, u32 v)
{
    char tmp[12];
    i32 n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v > 0) {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n > 0 && *p < 200) b[(*p)++] = tmp[--n];
    b[*p] = 0;
}

static void append_int(char *b, i32 *p, i32 v)
{
    if (v < 0) {
        if (*p < 200) b[(*p)++] = '-';
        append_uint(b, p, (u32)(-v));
    } else {
        append_uint(b, p, (u32)v);
    }
}

void app_main(void)
{
    char msg[220];
    i32 p;
    char kv[16];

    log("gpioapp: start (host API demo)");

    p = 0;
    append_str(msg, &p, "uptime_ms=");
    append_uint(msg, &p, (u32)host_uptime_ms());
    log(msg);

    /* persistent counter in /apps/gpioapp/.kv/count */
    i32 n = host_kv_get("count", 5, kv, (i32)sizeof(kv));
    u32 count = 0;
    for (i32 i = 0; i < n; i++) {
        if (kv[i] >= '0' && kv[i] <= '9') count = count * 10 + (u32)(kv[i] - '0');
    }
    count++;
    char vb[16];
    p = 0;
    append_uint(vb, &p, count);
    host_kv_set("count", 5, vb, p);
    i32 vlen = p;
    i32 mr = host_mqtt_publish("esp32s3/gpioapp", 16, vb, vlen);
    p = 0;
    append_str(msg, &p, "run_count=");
    append_uint(msg, &p, count);
    log(msg);
    p = 0;
    append_str(msg, &p, "mqtt_pub -> ");
    append_int(msg, &p, mr);
    log(msg);

    /* blink LAMP GPIO18 four times */
    host_log("blinking GPIO18 x4 (150ms)", 27);
    host_gpio_mode(18, 1);
    for (i32 i = 0; i < 4; i++) {
        host_gpio_set(18, 1);
        host_delay_ms(150);
        host_gpio_set(18, 0);
        host_delay_ms(150);
    }

    p = 0;
    append_str(msg, &p, "GPIO0(button)=");
    append_uint(msg, &p, (u32)host_gpio_get(0));
    log(msg);

    /* probe OLED address 0x3c on shared I2C bus */
    char ib[8];
    i32 ir = host_i2c_read(0x3c, 0, ib, 2);
    p = 0;
    append_str(msg, &p, "i2c 0x3c read -> ");
    append_int(msg, &p, ir);
    log(msg);

    /* HTTP GET from LAN store */
    char hb[256];
    const char *url = "http://192.168.1.10:8090/index.json";
    i32 hr = host_http_get(url, slen(url), hb, (i32)sizeof(hb));
    p = 0;
    append_str(msg, &p, "http_get -> ");
    append_int(msg, &p, hr);
    append_str(msg, &p, " bytes");
    log(msg);
    if (hr > 0) {
        i32 m = hr < 60 ? hr : 60;
        hb[m] = 0;
        log(hb);
    }
    log("gpioapp: done");
}
