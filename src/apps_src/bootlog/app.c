/* autostart demo app: logs a message and increments a persistent boot counter. */
typedef unsigned int u32;
typedef int i32;

__attribute__((import_module("env"), import_name("host_log"))) i32 host_log(const char *p, i32 len);
__attribute__((import_module("env"), import_name("host_kv_get"))) i32 host_kv_get(const char *k, i32 klen, char *out, i32 out_max);
__attribute__((import_module("env"), import_name("host_kv_set"))) i32 host_kv_set(const char *k, i32 klen, const char *v, i32 vlen);

static i32 slen(const char *s)
{
    i32 n = 0;
    while (s[n]) n++;
    return n;
}

static void log(const char *s) { host_log(s, slen(s)); }

void app_main(void)
{
    char kv[16];
    i32 n = host_kv_get("boots", 5, kv, (i32)sizeof(kv));
    u32 count = 0;
    for (i32 i = 0; i < n; i++) {
        if (kv[i] >= '0' && kv[i] <= '9') count = count * 10 + (u32)(kv[i] - '0');
    }
    count++;
    char vb[12];
    i32 p = 0;
    u32 v = count;
    char tmp[12];
    i32 t = 0;
    if (v == 0) tmp[t++] = '0';
    while (v > 0) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
    while (t > 0) vb[p++] = tmp[--t];
    host_kv_set("boots", 5, vb, p);
    log("bootlog: autostart app running");
    char msg[64];
    i32 m = 0;
    const char *pre = "boots=";
    while (*pre) msg[m++] = *pre++;
    for (i32 i = 0; i < p; i++) msg[m++] = vb[i];
    host_log(msg, m);
}
