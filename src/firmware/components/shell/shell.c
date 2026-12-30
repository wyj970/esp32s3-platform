#include "shell.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_console.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "shell";

#define SHELL_MAX_CMDS 96
#define SHELL_LINE_MAX 1024
#define SHELL_ARGS_MAX 40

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

/* ------------------------------------------------------------------ */
/* per-session environment                                             */
/* ------------------------------------------------------------------ */

int shell_env_set(shell_ctx_t *ctx, const char *name, const char *value)
{
    if (!ctx || !name || !name[0] || strlen(name) >= 24) {
        return -1;
    }
    for (const char *p = name; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_') {
            return -1;
        }
    }
    const char *val = value ? value : "";
    for (int i = 0; i < ctx->env_count; i++) {
        if (strcmp(ctx->env_names[i], name) == 0) {
            strlcpy(ctx->env_vals[i], val, sizeof(ctx->env_vals[i]));
            return 0;
        }
    }
    if (ctx->env_count >= SHELL_ENV_MAX) {
        return -1;
    }
    int i = ctx->env_count++;
    strlcpy(ctx->env_names[i], name, sizeof(ctx->env_names[i]));
    strlcpy(ctx->env_vals[i], val, sizeof(ctx->env_vals[i]));
    return 0;
}

int shell_env_unset(shell_ctx_t *ctx, const char *name)
{
    if (!ctx || !name) {
        return -1;
    }
    for (int i = 0; i < ctx->env_count; i++) {
        if (strcmp(ctx->env_names[i], name) == 0) {
            for (int j = i; j < ctx->env_count - 1; j++) {
                strlcpy(ctx->env_names[j], ctx->env_names[j + 1], sizeof(ctx->env_names[j]));
                strlcpy(ctx->env_vals[j], ctx->env_vals[j + 1], sizeof(ctx->env_vals[j]));
            }
            ctx->env_count--;
            return 0;
        }
    }
    return 0;
}

bool shell_env_lookup(const shell_ctx_t *ctx, const char *name, char *out, size_t cap)
{
    if (!ctx || !name || !out || cap == 0) {
        return false;
    }
    for (int i = 0; i < ctx->env_count; i++) {
        if (strcmp(ctx->env_names[i], name) == 0) {
            strlcpy(out, ctx->env_vals[i], cap);
            return true;
        }
    }
    if (strcmp(name, "USER") == 0 || strcmp(name, "LOGNAME") == 0) {
        snprintf(out, cap, "%s", ctx->username ? ctx->username : "admin");
        return true;
    }
    if (strcmp(name, "PWD") == 0) {
        snprintf(out, cap, "%s", ctx->cwd[0] ? ctx->cwd : "/");
        return true;
    }
    if (strcmp(name, "HOME") == 0) {
        snprintf(out, cap, "/storage/home/%s", ctx->username ? ctx->username : "admin");
        return true;
    }
    if (strcmp(name, "LANG") == 0) {
        snprintf(out, cap, "C.UTF-8");
        return true;
    }
    if (strcmp(name, "PATH") == 0) {
        snprintf(out, cap, "/usr/bin:/bin:/storage/bin");
        return true;
    }
    if (strcmp(name, "SHELL") == 0) {
        snprintf(out, cap, "/bin/sh");
        return true;
    }
    if (strcmp(name, "TERM") == 0) {
        snprintf(out, cap, "xterm-256color");
        return true;
    }
    out[0] = 0;
    return false;
}

/* ------------------------------------------------------------------ */
/* path resolution                                                     */
/* ------------------------------------------------------------------ */

void shell_resolve_path(shell_ctx_t *ctx, const char *in, char *out, size_t cap)
{
    char tmp[SHELL_PATH_MAX * 2];
    char home[64];
    shell_env_lookup(ctx, "HOME", home, sizeof(home));
    if (in && in[0] == '~' && (in[1] == 0 || in[1] == '/')) {
        snprintf(tmp, sizeof(tmp), "%s%s", home, in[1] ? in + 1 : "");
    } else {
        const char *base = (ctx && ctx->cwd[0]) ? ctx->cwd : "/";
        if (!in || !in[0]) {
            snprintf(tmp, sizeof(tmp), "%s", base);
        } else if (in[0] == '/') {
            snprintf(tmp, sizeof(tmp), "%s", in);
        } else {
            snprintf(tmp, sizeof(tmp), "%s/%s", base, in);
        }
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

    /* Map a few familiar Linux paths onto writable LittleFS areas. */
    const char *map[3][2] = {
        {"/tmp", "/storage/tmp"},
        {"/home", "/storage/home"},
        {"/root", "/storage/home/admin"},
    };
    for (int i = 0; i < 3; i++) {
        size_t mlen = strlen(map[i][0]);
        if (strncmp(out, map[i][0], mlen) == 0 && (out[mlen] == 0 || out[mlen] == '/')) {
            char rem[SHELL_PATH_MAX * 2];
            strlcpy(rem, out + mlen, sizeof(rem));
            snprintf(out, cap, "%s%s", map[i][1], rem);
            break;
        }
    }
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

/* ------------------------------------------------------------------ */
/* registration / serial console                                       */
/* ------------------------------------------------------------------ */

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

/* ------------------------------------------------------------------ */
/* line parser: ; && || |  > >> <  $VAR ~ * ?                           */
/* ------------------------------------------------------------------ */

typedef struct {
    shell_ctx_t *parent;
    FILE *fp;
    char *buf;
    size_t len;
    size_t cap;
    bool capture;
    bool overflow;
} sink_t;

static void sink_write(shell_ctx_t *ctx, const char *data, size_t len)
{
    sink_t *s = (sink_t *)ctx->user;
    if (!s) {
        return;
    }
    if (s->fp) {
        fwrite(data, 1, len, s->fp);
    } else if (s->capture) {
        if (s->len + len + 1 > s->cap) {
            size_t ncap = s->cap ? s->cap * 2 : 4096;
            while (ncap < s->len + len + 1) ncap *= 2;
            if (ncap > 262144) {
                ncap = 262144;
                len = ncap - s->len - 1;
                s->overflow = true;
            }
            char *nb = realloc(s->buf, ncap);
            if (!nb) {
                return;
            }
            s->buf = nb;
            s->cap = ncap;
        }
        memcpy(s->buf + s->len, data, len);
        s->len += len;
        s->buf[s->len] = 0;
    } else if (s->parent && s->parent->write) {
        s->parent->write(s->parent, data, len);
    }
}

static int shell_exec_argv(shell_ctx_t *ctx, int argc, char **argv)
{
    if (argc <= 0) {
        return 0;
    }
    const shell_cmd_t *c = shell_find(argv[0]);
    if (!c) {
        shell_ctx_printf(ctx, "%s: command not found\n", argv[0]);
        return 127;
    }
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        shell_ctx_printf(ctx, "usage: %s %s\n  %s\n", c->name, c->hint ? c->hint : "",
                         c->help ? c->help : "");
        return 0;
    }
    if ((c->min_role > 0 ? c->min_role : 0) > (ctx->role > 0 ? ctx->role : 0)) {
        shell_ctx_printf(ctx, "%s: permission denied (admin only)\n", c->name);
        return 126;
    }
    /* sleep is used by FinalShell polling; do not hold the global shell lock */
    if (strcmp(c->name, "sleep") == 0 || strcmp(c->name, "time") == 0) {
        return c->fn(ctx, argc, argv);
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

static bool wildcard_match(const char *pat, const char *str)
{
    if (*pat == 0) {
        return *str == 0;
    }
    if (*pat == '*') {
        while (*pat == '*') pat++;
        if (*pat == 0) return true;
        for (const char *s = str; ; s++) {
            if (wildcard_match(pat, s)) return true;
            if (*s == 0) break;
        }
        return false;
    }
    if (*pat == '?') {
        return *str ? wildcard_match(pat + 1, str + 1) : false;
    }
    return (*pat == *str) ? wildcard_match(pat + 1, str + 1) : false;
}

static int cmp_str_ptr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* Expand a single shell word: $VAR / ${VAR} and leading ~. Returns malloc'ed string. */
static char *expand_word(shell_ctx_t *ctx, const char *in)
{
    size_t cap = strlen(in) * 2 + 64;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t o = 0;
    const char *p = in;
    if (p[0] == '~' && (p[1] == 0 || p[1] == '/')) {
        char home[64];
        shell_env_lookup(ctx, "HOME", home, sizeof(home));
        size_t hl = strlen(home);
        while (o + hl + 1 > cap) { cap *= 2; out = realloc(out, cap); if (!out) return NULL; }
        memcpy(out + o, home, hl);
        o += hl;
        p++;
    }
    while (*p) {
        if (*p == '$' && p[1]) {
            char name[32];
            size_t nl = 0;
            if (p[1] == '{') {
                const char *q = strchr(p + 2, '}');
                if (q) {
                    nl = (size_t)(q - (p + 2));
                    if (nl >= sizeof(name)) nl = sizeof(name) - 1;
                    memcpy(name, p + 2, nl);
                    name[nl] = 0;
                    p = q + 1;
                } else {
                    name[0] = 0;
                    p++;
                }
            } else {
                const char *q = p + 1;
                while ((isalnum((unsigned char)*q) || *q == '_') && nl < sizeof(name) - 1) {
                    name[nl++] = *q++;
                }
                name[nl] = 0;
                p = (nl > 0) ? q : p + 1;
            }
            if (nl > 0) {
                char val[128];
                shell_env_lookup(ctx, name, val, sizeof(val));
                size_t vl = strlen(val);
                while (o + vl + 1 > cap) { cap *= 2; out = realloc(out, cap); if (!out) return NULL; }
                memcpy(out + o, val, vl);
                o += vl;
            }
            continue;
        }
        if (o + 2 > cap) { cap *= 2; out = realloc(out, cap); if (!out) return NULL; }
        out[o++] = *p++;
    }
    out[o] = 0;
    return out;
}

static int glob_add(shell_ctx_t *ctx, const char *pattern, char **out, int max, int n)
{
    const char *slash = strrchr(pattern, '/');
    char dirpart[256], base[128];
    if (slash) {
        size_t dl = (size_t)(slash - pattern);
        if (dl >= sizeof(dirpart)) dl = sizeof(dirpart) - 1;
        memcpy(dirpart, pattern, dl);
        dirpart[dl] = 0;
        if (dl == 0) strcpy(dirpart, "/");
        strlcpy(base, slash + 1, sizeof(base));
    } else {
        strcpy(dirpart, ".");
        strlcpy(base, pattern, sizeof(base));
    }
    char dirres[SHELL_PATH_MAX];
    shell_resolve_path(ctx, dirpart, dirres, sizeof(dirres));
    static const char *v_etc[] = {"passwd", "group", "hostname", "hosts", "os-release", "issue",
                                  "motd", "system-release", "redhat-release", NULL};
    static const char *v_proc[] = {"stat", "meminfo", "cpuinfo", "loadavg", "uptime", "version",
                                   "net", NULL};
    static const char *v_dev[] = {"null", "zero", "urandom", NULL};
    static const char *v_root[] = {"apps", "storage", "etc", "home", "proc", "dev", "tmp", NULL};
    const char **virt = NULL;
    if (strcmp(dirres, "/etc") == 0) virt = v_etc;
    else if (strcmp(dirres, "/proc") == 0) virt = v_proc;
    else if (strcmp(dirres, "/dev") == 0) virt = v_dev;
    else if (strcmp(dirres, "/") == 0) virt = v_root;
    if (virt) {
        for (int i = 0; virt[i] && n < max; i++) {
            if (virt[i][0] == '.' && base[0] != '.') continue;
            if (!wildcard_match(base, virt[i])) continue;
            char vp[SHELL_PATH_MAX + 40];
            if (strcmp(dirres, "/") == 0) snprintf(vp, sizeof(vp), "/%s", virt[i]);
            else snprintf(vp, sizeof(vp), "%s/%s", dirres, virt[i]);
            out[n] = strdup(vp);
            if (out[n]) n++;
        }
        return n;
    }
    DIR *d = opendir(dirres);
    if (!d) {
        return n;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < max) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (e->d_name[0] == '.' && base[0] != '.') continue;
        if (!wildcard_match(base, e->d_name)) continue;
        char full[512];
        if (strcmp(dirres, "/") == 0) {
            snprintf(full, sizeof(full), "/%s", e->d_name);
        } else {
            snprintf(full, sizeof(full), "%s/%s", dirres, e->d_name);
        }
        out[n] = strdup(full);
        if (out[n]) n++;
    }
    closedir(d);
    return n;
}

/* Execute one command stage: redirects, variable expansion, globbing. */
static int shell_exec_stage(shell_ctx_t *ctx, char *stage, const char *pipe_in, size_t pipe_in_len,
                            bool deliver_direct, char **cap_out, size_t *cap_len)
{
    char work[SHELL_LINE_MAX];
    strlcpy(work, stage, sizeof(work));
    char *raw[SHELL_ARGS_MAX];
    int rawc = esp_console_split_argv(work, raw, SHELL_ARGS_MAX);
    if (rawc <= 0) {
        return 0;
    }
    int out_mode = 0; /* 1 = >, 2 = >> */
    int in_mode = 0;
    char *out_path = NULL;
    char *in_path = NULL;
    char *clean[SHELL_ARGS_MAX];
    int cleanc = 0;
    for (int i = 0; i < rawc; i++) {
        char *t = raw[i];
        if (strcmp(t, ">") == 0 || strcmp(t, ">>") == 0 || strcmp(t, "<") == 0) {
            if (i + 1 < rawc) {
                if (t[0] == '<') { in_mode = 1; in_path = raw[++i]; }
                else { out_mode = (t[1] == '>') ? 2 : 1; out_path = raw[++i]; }
            }
            continue;
        }
        if (t[0] == '>' && t[1]) {
            out_mode = (t[1] == '>') ? 2 : 1;
            out_path = (t[1] == '>') ? t + 2 : t + 1;
            if (out_path && !*out_path && i + 1 < rawc) out_path = raw[++i];
            continue;
        }
        if (t[0] == '<' && t[1]) {
            in_mode = 1;
            in_path = t + 1;
            continue;
        }
        if (cleanc < SHELL_ARGS_MAX - 1) clean[cleanc++] = t;
    }
    if (cleanc == 0) {
        return 0;
    }

    char *alloc[SHELL_ARGS_MAX * 2];
    int acount = 0;
    char *argv[SHELL_ARGS_MAX];
    int argc = 0;
    for (int i = 0; i < cleanc && argc < SHELL_ARGS_MAX - 1; i++) {
        char *exp = expand_word(ctx, clean[i]);
        if (!exp) continue;
        alloc[acount++] = exp;
        if (strchr(exp, '*') || strchr(exp, '?')) {
            int before = argc;
            int added = glob_add(ctx, exp, argv, SHELL_ARGS_MAX - 1, argc);
            if (added > before) {
                for (int k = before; k < added; k++) alloc[acount++] = argv[k];
                argc = added;
            } else {
                argv[argc++] = exp;
            }
        } else {
            argv[argc++] = exp;
        }
    }
    argv[argc] = NULL;

    char *in_buf = NULL;
    size_t in_len = 0;
    if (pipe_in) {
        in_buf = (char *)pipe_in;
        in_len = pipe_in_len;
    } else if (in_mode && in_path) {
        char exp_path[256];
        char *ep = expand_word(ctx, in_path);
        strlcpy(exp_path, ep ? ep : in_path, sizeof(exp_path));
        free(ep);
        char rp[SHELL_PATH_MAX];
        shell_resolve_path(ctx, exp_path, rp, sizeof(rp));
        FILE *f = fopen(rp, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 512 * 1024) sz = 512 * 1024;
            if (sz < 0) sz = 0;
            in_buf = malloc((size_t)sz + 1);
            if (in_buf) {
                in_len = fread(in_buf, 1, (size_t)sz, f);
                in_buf[in_len] = 0;
            }
            fclose(f);
        } else {
            shell_ctx_printf(ctx, "sh: %s: No such file or directory\n", rp);
            for (int i = 0; i < acount; i++) free(alloc[i]);
            return 1;
        }
    } else if (ctx->in_data) {
        in_buf = (char *)ctx->in_data;
        in_len = ctx->in_len;
    }

    sink_t sink = {.parent = ctx};
    if (out_mode && out_path) {
        char exp_path[256];
        char *ep = expand_word(ctx, out_path);
        strlcpy(exp_path, ep ? ep : out_path, sizeof(exp_path));
        free(ep);
        char rp[SHELL_PATH_MAX];
        shell_resolve_path(ctx, exp_path, rp, sizeof(rp));
        sink.fp = fopen(rp, out_mode == 2 ? "ab" : "wb");
        if (!sink.fp) {
            shell_ctx_printf(ctx, "sh: %s: cannot open for writing\n", rp);
            if (in_mode && in_buf && in_buf != pipe_in && in_buf != ctx->in_data) free(in_buf);
            for (int i = 0; i < acount; i++) free(alloc[i]);
            return 1;
        }
    } else if (!deliver_direct) {
        sink.capture = true;
    }

    shell_ctx_t ec = *ctx;
    ec.write = sink_write;
    ec.user = &sink;
    ec.in_data = in_buf;
    ec.in_len = in_len;
    int rc = shell_exec_argv(&ec, argc, argv);

    /* persist cwd/env changes for the caller */
    strlcpy(ctx->cwd, ec.cwd, sizeof(ctx->cwd));
    ctx->env_count = ec.env_count;
    memcpy(ctx->env_names, ec.env_names, sizeof(ctx->env_names));
    memcpy(ctx->env_vals, ec.env_vals, sizeof(ctx->env_vals));

    if (sink.fp) {
        fclose(sink.fp);
    }
    if (in_buf && in_buf != pipe_in && in_buf != ctx->in_data) {
        free(in_buf);
    }
    for (int i = 0; i < acount; i++) free(alloc[i]);
    if (!deliver_direct && !out_mode) {
        *cap_out = sink.buf;
        *cap_len = sink.len;
    } else if (sink.buf) {
        free(sink.buf);
    }
    return rc;
}

static int shell_exec_pipeline(shell_ctx_t *ctx, char *line)
{
    char *stages[8];
    int nst = 0;
    char *p = line;
    while (nst < 7) {
        char *start = p;
        char q = 0;
        char *cutp = NULL;
        for (char *s = p; *s; s++) {
            if (q) {
                if (*s == q) q = 0;
            } else if (*s == '\'' || *s == '"') {
                q = *s;
            } else if (*s == '|') {
                cutp = s;
                break;
            }
        }
        if (cutp) {
            *cutp = 0;
            stages[nst++] = start;
            p = cutp + 1;
            if (*p == '|') p++;
        } else {
            stages[nst++] = start;
            break;
        }
    }
    int rc = 0;
    char *prev = NULL;
    size_t prev_len = 0;
    for (int i = 0; i < nst; i++) {
        char *s = stages[i];
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) continue;
        bool last = (i == nst - 1);
        char *out = NULL;
        size_t out_len = 0;
        rc = shell_exec_stage(ctx, s, prev, prev_len, last, &out, &out_len);
        if (prev) free(prev);
        prev = out;
        prev_len = out_len;
    }
    if (prev) free(prev);
    return rc;
}

static int shell_exec_andor(shell_ctx_t *ctx, char *line)
{
    int rc = 0;
    int pending = 0; /* 0 = run, 1 = skip until ||, 2 = skip until &&/; */
    char *p = line;
    for (;;) {
        char *start = p;
        char *op = NULL;
        int optype = 0; /* 1 &&, 2 || */
        char q = 0;
        for (char *s = p; *s; s++) {
            if (q) {
                if (*s == q) q = 0;
            } else if (*s == '\'' || *s == '"') {
                q = *s;
            } else if (s[0] == '&' && s[1] == '&') {
                op = s;
                optype = 1;
                break;
            } else if (s[0] == '|' && s[1] == '|') {
                op = s;
                optype = 2;
                break;
            }
        }
        if (op) {
            *op = 0;
        }
        bool run = false;
        if (pending == 0) run = true;
        else if (pending == 1 && optype == 2) run = true;
        else if (pending == 2 && optype == 1) run = true;
        if (run) {
            while (*start == ' ' || *start == '\t') start++;
            if (*start) rc = shell_exec_pipeline(ctx, start);
        }
        if (!op) break;
        if (pending == 0) {
            if (optype == 1) pending = (rc == 0) ? 0 : 1;
            else pending = (rc != 0) ? 0 : 2;
        } else if (pending == 1) {
            if (optype == 2) pending = 0;
            else pending = 1;
        } else {
            if (optype == 1) pending = (rc == 0) ? 0 : 2;
            else pending = 2;
        }
        p = op + 2;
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
    int last_rc = 0;
    char *seg = buf;
    while (seg) {
        char *next = NULL;
        char q = 0;
        for (char *p = seg; *p; p++) {
            if (q) {
                if (*p == q) q = 0;
            } else if (*p == '\'' || *p == '"') {
                q = *p;
            } else if (*p == ';') {
                *p = 0;
                next = p + 1;
                break;
            }
        }
        char *s = seg;
        while (*s == ' ' || *s == '\t') s++;
        if (*s && *s != '#') {
            last_rc = shell_exec_andor(ctx, s);
        }
        seg = next;
    }
    return last_rc;
}

/* ------------------------------------------------------------------ */
/* serial console                                                      */
/* ------------------------------------------------------------------ */

esp_err_t shell_serial_start(void)
{
    if (s_repl) {
        return ESP_OK;
    }
    s_serial_ctx.write = serial_write;
    s_serial_ctx.user = NULL;
    s_serial_ctx.is_ssh = false;
    s_serial_ctx.is_tty = false;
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
