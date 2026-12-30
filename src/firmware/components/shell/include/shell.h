#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct shell_ctx shell_ctx_t;
typedef int (*shell_cmd_fn_t)(shell_ctx_t *ctx, int argc, char **argv);

#define SHELL_ROLE_USER 0
#define SHELL_ROLE_ADMIN 1
#define SHELL_PATH_MAX 128
#define SHELL_ENV_MAX 8

typedef struct {
    const char *name;
    const char *help;
    const char *hint;
    shell_cmd_fn_t fn;
    int min_role; /* 0 = any logged-in user, 1 = admin only (positional initializers default to 0) */
} shell_cmd_t;

struct shell_ctx {
    void (*write)(shell_ctx_t *ctx, const char *data, size_t len);
    void *user;
    bool is_ssh;
    bool is_tty;
    const char *username; /* login name ("admin" for the serial console) */
    int role;             /* SHELL_ROLE_USER or SHELL_ROLE_ADMIN */
    char cwd[SHELL_PATH_MAX]; /* current directory, POSIX-style ("/" or "/storage", "/apps/...") */
    const char *in_data;  /* optional stdin for pipes / redirection */
    size_t in_len;
    char env_names[SHELL_ENV_MAX][24];
    char env_vals[SHELL_ENV_MAX][64];
    int env_count;
};

/* Resolve an absolute/relative path against ctx->cwd, normalizing "." and "..".
 * Empty/NULL "in" resolves to the current directory. Output always starts with '/'. */
void shell_resolve_path(shell_ctx_t *ctx, const char *in, char *out, size_t cap);

void shell_ctx_puts(shell_ctx_t *ctx, const char *s);
void shell_ctx_printf(shell_ctx_t *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void shell_ctx_vprintf(shell_ctx_t *ctx, const char *fmt, va_list ap);

esp_err_t shell_register(const shell_cmd_t *cmd);
esp_err_t shell_register_many(const shell_cmd_t *cmds, size_t n);
const shell_cmd_t *shell_find(const char *name);
const shell_cmd_t *shell_get(int idx);
int shell_count(void);

/* Environment helpers (per-session storage for export/$VAR expansion). */
int shell_env_set(shell_ctx_t *ctx, const char *name, const char *value);
int shell_env_unset(shell_ctx_t *ctx, const char *name);
bool shell_env_lookup(const shell_ctx_t *ctx, const char *name, char *out, size_t cap);

/* Parse and execute one line on the given context (used by SSH and tests). */
int shell_exec_line(shell_ctx_t *ctx, const char *line);

/* Start the USB-Serial/JTAG REPL using esp_console (trampoline to shared table). */
esp_err_t shell_serial_start(void);

/* Default serial context (usable for direct output from commands). */
shell_ctx_t *shell_serial_ctx(void);

/* Command helper: parse a decimal or 0x-prefixed integer; returns 0 on success. */
int shell_parse_int(const char *s, long *out);
