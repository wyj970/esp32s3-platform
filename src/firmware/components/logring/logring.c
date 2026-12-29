#include "logring.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#define LOGRING_SIZE 8192

static char s_ring[LOGRING_SIZE];
static volatile size_t s_head; /* next write position */
static volatile size_t s_used;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_orig;
static bool s_inited;

static void ring_append(const char *data, size_t len)
{
    if (len == 0) return;
    portENTER_CRITICAL(&s_mux);
    for (size_t i = 0; i < len; i++) {
        s_ring[s_head] = data[i];
        s_head = (s_head + 1) % LOGRING_SIZE;
        if (s_used < LOGRING_SIZE) s_used++;
    }
    portEXIT_CRITICAL(&s_mux);
}

static int log_hook(const char *fmt, va_list args)
{
    char buf[512];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(buf, sizeof(buf), fmt, copy);
    va_end(copy);
    if (n > 0) {
        size_t len = (size_t)n;
        if (len >= sizeof(buf)) len = sizeof(buf) - 1;
        ring_append(buf, len);
    }
    if (s_orig) {
        return s_orig(fmt, args);
    }
    return n;
}

void logring_init(void)
{
    if (s_inited) return;
    s_inited = true;
    s_head = 0;
    s_used = 0;
    s_orig = esp_log_set_vprintf(log_hook);
}

int logring_read(char *out, size_t cap)
{
    if (!out || cap == 0) return 0;
    portENTER_CRITICAL(&s_mux);
    size_t used = s_used;
    size_t start = (s_head + LOGRING_SIZE - used) % LOGRING_SIZE;
    size_t n = used < cap - 1 ? used : cap - 1;
    for (size_t i = 0; i < n; i++) {
        out[i] = s_ring[(start + i) % LOGRING_SIZE];
    }
    out[n] = 0;
    portEXIT_CRITICAL(&s_mux);
    return (int)n;
}

void logring_clear(void)
{
    portENTER_CRITICAL(&s_mux);
    s_head = 0;
    s_used = 0;
    portEXIT_CRITICAL(&s_mux);
}
