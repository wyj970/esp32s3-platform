#include "shell.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_console.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "shell";

#define SHELL_MAX_CMDS 64
#define SHELL_LINE_MAX 1024

static const shell_cmd_t *s_cmds[SHELL_MAX_CMDS];
static int s_cmd_count;
static SemaphoreHandle_t s_lock;
static shell_ctx_t s_serial_ctx;
static esp_console_repl_t *s_repl;
static bool s_console_ready;

static void serial_write(shell_ctx_t *ctx, const char *data, size_t len)
{
    (void)ctx;
    fwrite(data, 1, len, stdout);
    fflush(stdout);
}

shell_ctx_t *shell_serial_ctx(void)
{
    return &s_serial_ctx;
}

void shell_ctx_vprintf(shell_ctx_t *ctx, const char *fmt, va_list ap)
{
    if (!ctx || !ctx->write) {
        return;
    }
    char buf[1024];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n < 0) {
        return;
    }
    size_t len = (size_t)n;
    if (len > sizeof(buf) - 1) {
        len = sizeof(buf) - 1;
    }
    ctx->write(ctx, buf, len);
}

void shell_ctx_printf(shell_ctx_t *ctx, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    shell_ctx_vprintf(ctx, fmt, ap);
    va_end(ap);
}

void shell_ctx_puts(shell_ctx_t *ctx, const char *s)
{
    if (!ctx || !ctx->write || !s) {
        return;
    }
    ctx->write(ctx, s, strlen(s));
}

void shell_resolve_path(shell_ctx_t *ctx, const char *in, char *out, size_t cap)
{
    char tmp[SHELL_PATH_MAX * 2];
    const char *base = (ctx && ctx->cwd[0]) ? ctx->cwd : "/";
    if (!in || !in[0]) {
        snprintf(tmp, sizeof(tmp), "%s", base);
    } else if (in[0] == '/') {
        snprintf(tmp, sizeof(tmp), "%s", in);
    } else {
        snprintf(tmp, sizeof(tmp), "%s/%s", base, in);
    }
    char *parts[32];
    int np = 0;
    char *save = NULL;
    for (char *tok = strtok_r(tmp, "/", &save); tok && np < 32; tok = strtok_r(NULL, "/", &save)) {
        if (strcmp(tok, ".") == 0) {
            continue;
        }
        if (strcmp(tok, "..") == 0) {
            if (np > 0) np--;
            continue;
        }
        parts[np++] = tok;
    }
    size_t off = 0;
    if (cap < 2) {
        if (cap) out[0] = 0;
        return;
    }
    out[off++] = '/';
    for (int i = 0; i < np; i++) {
        int n = snprintf(out + off, cap - off, "%s%s", i ? "/" : "", parts[i]);
        if (n < 0) break;
        if ((size_t)n >= cap - off) {
            off = cap - 1;
            break;
        }
        off += (size_t)n;
    }
    out[off] = 0;
}

int shell_parse_int(const char *s, long *out)
{
    if (!s || !*s) {
        return -1;
    }
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end == s || *end != '\0') {
        return -1;
    }
    *out = v;
    return 0;
}

static int console_trampoline(int argc, char **argv)
{
    if (argc <= 0) {
        return -1;
    }
    const shell_cmd_t *c = shell_find(argv[0]);
    if (!c) {
        shell_ctx_printf(&s_serial_ctx, "%s: command not found\n", argv[0]);
        return 127;
    }
    if ((c->min_role > 0 ? c->min_role : 0) > (s_serial_ctx.role > 0 ? s_serial_ctx.role : 0)) {
        shell_ctx_printf(&s_serial_ctx, "%s: permission denied (admin only)\n", c->name);
        return 126;
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    int rc = c->fn(&s_serial_ctx, argc, argv);
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    return rc;
}

static esp_err_t register_console_cmd(const shell_cmd_t *cmd)
{
    esp_console_cmd_t c = {
        .command = cmd->name,
        .help = cmd->help,
        .hint = cmd->hint,
        .func = console_trampoline,
    };
    return esp_console_cmd_register(&c);
}

esp_err_t shell_register(const shell_cmd_t *cmd)
{
    if (!cmd || !cmd->name || !cmd->fn) {
        return ESP_ERR_INVALID_ARG;
    }
    if (shell_find(cmd->name)) {
        ESP_LOGW(TAG, "duplicate command %s", cmd->name);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_cmd_count >= SHELL_MAX_CMDS) {
        return ESP_ERR_NO_MEM;
    }
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
    s_cmds[s_cmd_count++] = cmd;
    if (s_console_ready) {
        register_console_cmd(cmd);
    }
    return ESP_OK;
}

esp_err_t shell_register_many(const shell_cmd_t *cmds, size_t n)
{
    esp_err_t err = ESP_OK;
    for (size_t i = 0; i < n; i++) {
        esp_err_t e = shell_register(&cmds[i]);
        if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
            err = e;
        }
    }
    return err;
}

const shell_cmd_t *shell_find(const char *name)
{
    if (!name) {
        return NULL;
    }
    for (int i = 0; i < s_cmd_count; i++) {
        if (strcmp(s_cmds[i]->name, name) == 0) {
            return s_cmds[i];
        }
    }
    return NULL;
}

const shell_cmd_t *shell_get(int idx)
{
    if (idx < 0 || idx >= s_cmd_count) {
        return NULL;
    }
    return s_cmds[idx];
}

int shell_count(void)
{
    return s_cmd_count;
}

static int shell_exec_one(shell_ctx_t *ctx, char *buf)
{
    char *argv[32];
    int argc = esp_console_split_argv(buf, argv, sizeof(argv) / sizeof(argv[0]));
    if (argc <= 0) {
        return 0;
    }
    const shell_cmd_t *c = shell_find(argv[0]);
    if (!c) {
        shell_ctx_printf(ctx, "%s: command not found\n", argv[0]);
        return 127;
    }
    if ((c->min_role > 0 ? c->min_role : 0) > (ctx->role > 0 ? ctx->role : 0)) {
        shell_ctx_printf(ctx, "%s: permission denied (admin only)\n", c->name);
        return 126;
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    int rc = c->fn(ctx, argc, argv);
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
    return rc;
}

int shell_exec_line(shell_ctx_t *ctx, const char *line)
{
    if (!ctx || !line) {
        return -1;
    }
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    if (*line == '\0' || *line == '#') {
        return 0;
    }
    char buf[SHELL_LINE_MAX];
    if (strlen(line) >= sizeof(buf)) {
        shell_ctx_puts(ctx, "error: line too long\n");
        return -1;
    }
    strcpy(buf, line);
    /* Support ';' separated command lists (used by FinalShell monitor scripts).
     * Semicolons inside single/double quotes are preserved. */
    int last_rc = 0;
    char *seg = buf;
    while (seg) {
        char *next = NULL;
        char q = 0;
        for (char *p = seg; *p; p++) {
            if (q) {
                if (*p == q) {
                    q = 0;
                }
            } else if (*p == '\'' || *p == '"') {
                q = *p;
            } else if (*p == ';') {
                *p = 0;
                next = p + 1;
                break;
            }
        }
        char *s = seg;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        if (*s && *s != '#') {
            last_rc = shell_exec_one(ctx, s);
        }
        seg = next;
    }
    return last_rc;
}

esp_err_t shell_serial_start(void)
{
    if (s_repl) {
        return ESP_OK;
    }
    s_serial_ctx.write = serial_write;
    s_serial_ctx.user = NULL;
    s_serial_ctx.is_ssh = false;
    s_serial_ctx.username = "admin";
    s_serial_ctx.role = SHELL_ROLE_ADMIN;
    strlcpy(s_serial_ctx.cwd, "/", sizeof(s_serial_ctx.cwd));

    for (int i = 0; i < s_cmd_count; i++) {
        register_console_cmd(s_cmds[i]);
    }

    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "esp32s3> ";
    repl_config.max_cmdline_length = 256;
    repl_config.max_history_len = 24;
    repl_config.task_stack_size = 12288;
    repl_config.task_priority = 2;

    esp_console_dev_usb_serial_jtag_config_t hw_config =
        ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    esp_err_t err = esp_console_new_repl_usb_serial_jtag(&hw_config, &repl_config, &s_repl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_console_new_repl_usb_serial_jtag failed: %s", esp_err_to_name(err));
        return err;
    }
    /* replace esp_console's builtin help with our shared help command */
    esp_console_deregister_help_command();
    const shell_cmd_t *help_cmd = shell_find("help");
    if (help_cmd) {
        register_console_cmd(help_cmd);
    }
    s_console_ready = true;
    err = esp_console_start_repl(s_repl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_console_start_repl failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "serial console started");
    return ESP_OK;
}
