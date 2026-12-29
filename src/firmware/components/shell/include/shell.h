#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct shell_ctx shell_ctx_t;
typedef int (*shell_cmd_fn_t)(shell_ctx_t *ctx, int argc, char **argv);

typedef struct {
    const char *name;
    const char *help;
    const char *hint;
    shell_cmd_fn_t fn;
} shell_cmd_t;

struct shell_ctx {
    void (*write)(shell_ctx_t *ctx, const char *data, size_t len);
    void *user;
    bool is_ssh;
};

void shell_ctx_puts(shell_ctx_t *ctx, const char *s);
void shell_ctx_printf(shell_ctx_t *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void shell_ctx_vprintf(shell_ctx_t *ctx, const char *fmt, va_list ap);

esp_err_t shell_register(const shell_cmd_t *cmd);
esp_err_t shell_register_many(const shell_cmd_t *cmds, size_t n);
const shell_cmd_t *shell_find(const char *name);
const shell_cmd_t *shell_get(int idx);
int shell_count(void);

/* Parse and execute one line on the given context (used by SSH and tests). */
int shell_exec_line(shell_ctx_t *ctx, const char *line);

/* Start the USB-Serial/JTAG REPL using esp_console (trampoline to shared table). */
esp_err_t shell_serial_start(void);

/* Default serial context (usable for direct output from commands). */
shell_ctx_t *shell_serial_ctx(void);

/* Command helper: parse a decimal or 0x-prefixed integer; returns 0 on success. */
int shell_parse_int(const char *s, long *out);
