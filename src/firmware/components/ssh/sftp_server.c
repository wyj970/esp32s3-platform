/* Minimal SFTP v3 server over SSH subsystem "sftp".
 * Maps requests to the device VFS: virtual root "/" exposes /storage and /apps.
 */
#include "sftp_server.h"

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_log.h"

static const char *TAG = "sftp";

#define SFTP_MAX_HANDLES 12
#define SFTP_READ_MAX 16384
#define SFTP_OB_SIZE 18000
#define SFTP_RX_MAX 70000

/* packet types */
#define SSH_FXP_INIT 1
#define SSH_FXP_VERSION 2
#define SSH_FXP_OPEN 3
#define SSH_FXP_CLOSE 4
#define SSH_FXP_READ 5
#define SSH_FXP_WRITE 6
#define SSH_FXP_LSTAT 7
#define SSH_FXP_FSTAT 8
#define SSH_FXP_SETSTAT 9
#define SSH_FXP_FSETSTAT 10
#define SSH_FXP_OPENDIR 11
#define SSH_FXP_READDIR 12
#define SSH_FXP_REMOVE 13
#define SSH_FXP_MKDIR 14
#define SSH_FXP_RMDIR 15
#define SSH_FXP_REALPATH 16
#define SSH_FXP_STAT 17
#define SSH_FXP_RENAME 18
#define SSH_FXP_READLINK 19
#define SSH_FXP_SYMLINK 20
#define SSH_FXP_STATUS 101
#define SSH_FXP_HANDLE 102
#define SSH_FXP_DATA 103
#define SSH_FXP_NAME 104
#define SSH_FXP_ATTRS 105
#define SSH_FXP_EXTENDED 200

/* status codes */
#define SFTP_OK 0
#define SFTP_EOF 1
#define SFTP_NO_SUCH_FILE 2
#define SFTP_PERMISSION_DENIED 3
#define SFTP_FAILURE 4
#define SFTP_OP_UNSUPPORTED 8

/* open flags */
#define SFTP_FXF_READ 0x01
#define SFTP_FXF_WRITE 0x02
#define SFTP_FXF_APPEND 0x04
#define SFTP_FXF_CREAT 0x08
#define SFTP_FXF_TRUNC 0x10
#define SFTP_FXF_EXCL 0x20

typedef struct {
    bool used;
    uint8_t kind; /* 1 = file, 2 = dir, 3 = virtual root dir */
    FILE *fp;
    DIR *dp;
    int root_idx;
    char path[160];
} sftp_handle_t;

struct sftp_session {
    uint8_t *rx;
    size_t rx_len;
    size_t rx_cap;
    uint8_t *ob; /* response body scratch buffer */
    sftp_send_fn send;
    void *user;
    sftp_handle_t handles[SFTP_MAX_HANDLES];
};

typedef struct {
    uint8_t *d;
    size_t len;
    size_t cap;
    bool err;
} owb_t;

static void ob_init(owb_t *b, uint8_t *mem, size_t cap)
{
    b->d = mem;
    b->len = 0;
    b->cap = cap;
    b->err = false;
}

static void ob_put(owb_t *b, const void *p, size_t n)
{
    if (b->err || b->len + n > b->cap) {
        b->err = true;
        return;
    }
    memcpy(b->d + b->len, p, n);
    b->len += n;
}

static void ob_u8(owb_t *b, uint8_t v)
{
    ob_put(b, &v, 1);
}

static void ob_u32(owb_t *b, uint32_t v)
{
    uint8_t t[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    ob_put(b, t, 4);
}

static void ob_u64(owb_t *b, uint64_t v)
{
    ob_u32(b, (uint32_t)(v >> 32));
    ob_u32(b, (uint32_t)v);
}

static void ob_str(owb_t *b, const void *p, size_t n)
{
    ob_u32(b, (uint32_t)n);
    ob_put(b, p, n);
}

static void ob_cstr(owb_t *b, const char *s)
{
    ob_str(b, s, strlen(s));
}

typedef struct {
    const uint8_t *d;
    size_t len;
    size_t pos;
    bool err;
} orb_t;

static void obr_init(orb_t *r, const uint8_t *d, size_t len)
{
    r->d = d;
    r->len = len;
    r->pos = 0;
    r->err = false;
}

static uint32_t obr_u32(orb_t *r)
{
    if (r->err || r->pos + 4 > r->len) {
        r->err = true;
        return 0;
    }
    uint32_t v = ((uint32_t)r->d[r->pos] << 24) | ((uint32_t)r->d[r->pos + 1] << 16) |
                 ((uint32_t)r->d[r->pos + 2] << 8) | r->d[r->pos + 3];
    r->pos += 4;
    return v;
}

static uint64_t obr_u64(orb_t *r)
{
    uint64_t hi = obr_u32(r);
    uint64_t lo = obr_u32(r);
    return (hi << 32) | lo;
}

static bool obr_bytes(orb_t *r, const uint8_t **out, size_t *n)
{
    uint32_t l = obr_u32(r);
    if (r->err || l > r->len || r->pos + l > r->len) {
        r->err = true;
        return false;
    }
    *out = r->d + r->pos;
    *n = l;
    r->pos += l;
    return true;
}

static bool obr_path(orb_t *r, char *out, size_t cap)
{
    const uint8_t *p;
    size_t n;
    if (!obr_bytes(r, &p, &n)) return false;
    size_t c = n < cap - 1 ? n : cap - 1;
    memcpy(out, p, c);
    out[c] = 0;
    return true;
}

static uint32_t load_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void store_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Normalize a client path against virtual root "/". Handles ".", ".." and missing leading '/'. */
static void normalize_path(const char *in, char *out, size_t cap)
{
    char tmp[320];
    if (!in || !in[0]) {
        strlcpy(tmp, "/", sizeof(tmp));
    } else if (in[0] == '/') {
        strlcpy(tmp, in, sizeof(tmp));
    } else {
        snprintf(tmp, sizeof(tmp), "/%s", in);
    }
    char *parts[24];
    int np = 0;
    char *save = NULL;
    for (char *tok = strtok_r(tmp, "/", &save); tok && np < 24; tok = strtok_r(NULL, "/", &save)) {
        if (strcmp(tok, ".") == 0) continue;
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

static uint32_t errno_to_sftp(int e)
{
    switch (e) {
    case ENOENT: return SFTP_NO_SUCH_FILE;
    case EACCES:
    case EPERM: return SFTP_PERMISSION_DENIED;
    default: return SFTP_FAILURE;
    }
}

static void sftp_send_packet(sftp_session_t *s, uint8_t type, const uint8_t *body, size_t blen)
{
    if (!s->send) return;
    uint8_t hdr[5];
    store_be32(hdr, (uint32_t)(blen + 1));
    hdr[4] = type;
    s->send(s->user, hdr, 5);
    if (blen) s->send(s->user, body, blen);
}

static void reply_status(sftp_session_t *s, uint32_t reqid, uint32_t code, const char *msg)
{
    owb_t wb;
    ob_init(&wb, s->ob, SFTP_OB_SIZE);
    ob_u32(&wb, reqid);
    ob_u32(&wb, code);
    ob_cstr(&wb, msg ? msg : "");
    ob_cstr(&wb, "");
    if (!wb.err) sftp_send_packet(s, SSH_FXP_STATUS, s->ob, wb.len);
}

static void ob_attrs(owb_t *wb, const struct stat *st, bool make_dir)
{
    uint32_t mtime = 0;
    uint64_t size = 0;
    bool is_dir = make_dir;
    if (st) {
        size = (uint64_t)st->st_size;
        is_dir = S_ISDIR(st->st_mode);
        mtime = (uint32_t)st->st_mtime;
    }
    uint32_t flags = 0x0F; /* SIZE | UIDGID | PERMISSIONS | ACMODTIME */
    ob_u32(wb, flags);
    ob_u64(wb, size);
    ob_u32(wb, 0); /* uid */
    ob_u32(wb, 0); /* gid */
    ob_u32(wb, (uint32_t)((is_dir ? 0040755 : 0100644)));
    ob_u32(wb, mtime);
    ob_u32(wb, mtime);
}

static void ob_longname(char *out, size_t cap, const char *name, const struct stat *st, bool is_dir)
{
    char date[32] = "Jan  1 00:00";
    uint64_t size = 0;
    if (st) {
        size = (uint64_t)st->st_size;
        time_t t = (time_t)st->st_mtime;
        if (t > 0) {
            struct tm tm;
            localtime_r(&t, &tm);
            strftime(date, sizeof(date), "%b %e %H:%M", &tm);
        }
    }
    snprintf(out, cap, "%c%s 1 root root %llu %s %s", is_dir ? 'd' : '-',
             is_dir ? "rwxr-xr-x" : "rw-r--r--", (unsigned long long)size, date, name);
}

static void reply_name_single(sftp_session_t *s, uint32_t reqid, const char *name,
                              const struct stat *st, bool is_dir)
{
    owb_t wb;
    ob_init(&wb, s->ob, SFTP_OB_SIZE);
    ob_u32(&wb, reqid);
    ob_u32(&wb, 1);
    ob_cstr(&wb, name);
    char ln[320];
    ob_longname(ln, sizeof(ln), name, st, is_dir);
    ob_cstr(&wb, ln);
    ob_attrs(&wb, st, is_dir);
    if (!wb.err) sftp_send_packet(s, SSH_FXP_NAME, s->ob, wb.len);
}

static uint32_t handle_alloc(sftp_session_t *s)
{
    for (uint32_t i = 0; i < SFTP_MAX_HANDLES; i++) {
        if (!s->handles[i].used) {
            memset(&s->handles[i], 0, sizeof(s->handles[i]));
            s->handles[i].used = true;
            return i;
        }
    }
    return UINT32_MAX;
}

static void reply_handle(sftp_session_t *s, uint32_t reqid, uint32_t id)
{
    owb_t wb;
    ob_init(&wb, s->ob, SFTP_OB_SIZE);
    ob_u32(&wb, reqid);
    uint8_t h[4];
    store_be32(h, id);
    ob_str(&wb, h, 4);
    if (!wb.err) sftp_send_packet(s, SSH_FXP_HANDLE, s->ob, wb.len);
}

static sftp_handle_t *handle_from_req(sftp_session_t *s, orb_t *r)
{
    const uint8_t *h;
    size_t n;
    if (!obr_bytes(r, &h, &n) || n != 4) return NULL;
    uint32_t id = load_be32(h);
    if (id >= SFTP_MAX_HANDLES || !s->handles[id].used) return NULL;
    return &s->handles[id];
}

static void handle_close(sftp_handle_t *h)
{
    if (h->fp) fclose(h->fp);
    if (h->dp) closedir(h->dp);
    memset(h, 0, sizeof(*h));
}

static void handle_open(sftp_session_t *s, orb_t *r, uint32_t reqid)
{
    char raw[200], path[200];
    if (!obr_path(r, raw, sizeof(raw))) return;
    normalize_path(raw, path, sizeof(path));
    uint32_t pflags = obr_u32(r);
    if (r->err) return;
    if (strcmp(path, "/") == 0 || strcmp(path, "/apps") == 0 || strcmp(path, "/storage") == 0) {
        reply_status(s, reqid, SFTP_FAILURE, "cannot open directory");
        return;
    }
    bool read = (pflags & SFTP_FXF_READ) != 0;
    bool write = (pflags & SFTP_FXF_WRITE) != 0;
    bool append = (pflags & SFTP_FXF_APPEND) != 0;
    bool creat = (pflags & SFTP_FXF_CREAT) != 0;
    bool trunc = (pflags & SFTP_FXF_TRUNC) != 0;
    bool excl = (pflags & SFTP_FXF_EXCL) != 0;
    const char *mode;
    if (read && write) {
        mode = (creat || trunc) ? "w+b" : "r+b";
    } else if (write) {
        mode = append ? "ab" : ((creat || trunc) ? "wb" : "r+b");
    } else {
        mode = "rb";
    }
    if (excl && creat) {
        struct stat st;
        if (stat(path, &st) == 0) {
            reply_status(s, reqid, SFTP_FAILURE, "file exists");
            return;
        }
    }
    FILE *fp = fopen(path, mode);
    if (!fp) {
        reply_status(s, reqid, errno_to_sftp(errno), "open failed");
        return;
    }
    uint32_t id = handle_alloc(s);
    if (id == UINT32_MAX) {
        fclose(fp);
        reply_status(s, reqid, SFTP_FAILURE, "too many open handles");
        return;
    }
    sftp_handle_t *h = &s->handles[id];
    h->kind = 1;
    h->fp = fp;
    strlcpy(h->path, path, sizeof(h->path));
    reply_handle(s, reqid, id);
}

static void handle_read(sftp_session_t *s, orb_t *r, uint32_t reqid)
{
    sftp_handle_t *h = handle_from_req(s, r);
    uint64_t off = obr_u64(r);
    uint32_t len = obr_u32(r);
    if (r->err) return;
    if (!h || h->kind != 1) {
        reply_status(s, reqid, SFTP_FAILURE, "invalid handle");
        return;
    }
    if (len > SFTP_READ_MAX) len = SFTP_READ_MAX;
    if (off > 0x7FFFFFFFULL) {
        reply_status(s, reqid, SFTP_EOF, "eof");
        return;
    }
    if (fseek(h->fp, (long)off, SEEK_SET) != 0) {
        reply_status(s, reqid, SFTP_FAILURE, "seek failed");
        return;
    }
    /* SSH_FXP_DATA body: reqid + string(data) */
    uint8_t *ob = s->ob;
    store_be32(ob, reqid);
    size_t n = fread(ob + 8, 1, len, h->fp);
    if (n == 0) {
        if (ferror(h->fp)) {
            reply_status(s, reqid, SFTP_FAILURE, "read failed");
        } else {
            reply_status(s, reqid, SFTP_EOF, "eof");
        }
        return;
    }
    store_be32(ob + 4, (uint32_t)n);
    sftp_send_packet(s, SSH_FXP_DATA, ob, 8 + n);
}

static void handle_write(sftp_session_t *s, orb_t *r, uint32_t reqid)
{
    sftp_handle_t *h = handle_from_req(s, r);
    uint64_t off = obr_u64(r);
    const uint8_t *data;
    size_t n;
    if (r->err || !obr_bytes(r, &data, &n)) return;
    if (!h || h->kind != 1) {
        reply_status(s, reqid, SFTP_FAILURE, "invalid handle");
        return;
    }
    if (off > 0x7FFFFFFFULL) {
        reply_status(s, reqid, SFTP_FAILURE, "offset too large");
        return;
    }
    if (fseek(h->fp, (long)off, SEEK_SET) != 0) {
        reply_status(s, reqid, SFTP_FAILURE, "seek failed");
        return;
    }
    size_t w = n ? fwrite(data, 1, n, h->fp) : 0;
    if (w != n) {
        reply_status(s, reqid, SFTP_FAILURE, "write failed");
        return;
    }
    fflush(h->fp);
    reply_status(s, reqid, SFTP_OK, "");
}

static void reply_stat_path(sftp_session_t *s, uint32_t reqid, const char *raw)
{
    char path[200];
    normalize_path(raw, path, sizeof(path));
    if (strcmp(path, "/") == 0) {
        owb_t wb;
        ob_init(&wb, s->ob, SFTP_OB_SIZE);
        ob_u32(&wb, reqid);
        ob_attrs(&wb, NULL, true);
        if (!wb.err) sftp_send_packet(s, SSH_FXP_ATTRS, s->ob, wb.len);
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        reply_status(s, reqid, errno_to_sftp(errno), "stat failed");
        return;
    }
    owb_t wb;
    ob_init(&wb, s->ob, SFTP_OB_SIZE);
    ob_u32(&wb, reqid);
    ob_attrs(&wb, &st, S_ISDIR(st.st_mode));
    if (!wb.err) sftp_send_packet(s, SSH_FXP_ATTRS, s->ob, wb.len);
}

static void handle_opendir(sftp_session_t *s, orb_t *r, uint32_t reqid)
{
    char raw[200], path[200];
    if (!obr_path(r, raw, sizeof(raw))) return;
    normalize_path(raw, path, sizeof(path));
    uint32_t id = handle_alloc(s);
    if (id == UINT32_MAX) {
        reply_status(s, reqid, SFTP_FAILURE, "too many open handles");
        return;
    }
    sftp_handle_t *h = &s->handles[id];
    strlcpy(h->path, path, sizeof(h->path));
    if (strcmp(path, "/") == 0) {
        h->kind = 3;
        h->root_idx = 0;
        reply_handle(s, reqid, id);
        return;
    }
    DIR *d = opendir(path);
    if (!d) {
        memset(h, 0, sizeof(*h));
        reply_status(s, reqid, errno_to_sftp(errno), "opendir failed");
        return;
    }
    h->kind = 2;
    h->dp = d;
    reply_handle(s, reqid, id);
}

static void handle_readdir(sftp_session_t *s, orb_t *r, uint32_t reqid)
{
    sftp_handle_t *h = handle_from_req(s, r);
    if (!h || (h->kind != 2 && h->kind != 3)) {
        reply_status(s, reqid, SFTP_FAILURE, "invalid dir handle");
        return;
    }
    if (h->kind == 3) {
        if (h->root_idx == 0) {
            h->root_idx++;
            reply_name_single(s, reqid, "apps", NULL, true);
        } else if (h->root_idx == 1) {
            h->root_idx++;
            reply_name_single(s, reqid, "storage", NULL, true);
        } else {
            reply_status(s, reqid, SFTP_EOF, "eof");
        }
        return;
    }
    struct dirent *e = readdir(h->dp);
    while (e && (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)) {
        e = readdir(h->dp);
    }
    if (!e) {
        reply_status(s, reqid, SFTP_EOF, "eof");
        return;
    }
    char full[512];
    snprintf(full, sizeof(full), "%s/%s", h->path, e->d_name);
    struct stat st;
    bool ok = (stat(full, &st) == 0);
    bool is_dir = ok && S_ISDIR(st.st_mode);
    owb_t wb;
    ob_init(&wb, s->ob, SFTP_OB_SIZE);
    ob_u32(&wb, reqid);
    ob_u32(&wb, 1);
    ob_cstr(&wb, e->d_name);
    char ln[320];
    ob_longname(ln, sizeof(ln), e->d_name, ok ? &st : NULL, is_dir);
    ob_cstr(&wb, ln);
    ob_attrs(&wb, ok ? &st : NULL, is_dir);
    if (!wb.err) sftp_send_packet(s, SSH_FXP_NAME, s->ob, wb.len);
}

static void handle_packet(sftp_session_t *s, uint8_t type, const uint8_t *body, size_t blen)
{
    orb_t r;
    obr_init(&r, body, blen);
    if (type == SSH_FXP_INIT) {
        uint32_t ver = obr_u32(&r);
        ESP_LOGI(TAG, "SFTP init (client version %lu)", (unsigned long)ver);
        owb_t wb;
        ob_init(&wb, s->ob, SFTP_OB_SIZE);
        ob_u32(&wb, 3);
        if (!wb.err) sftp_send_packet(s, SSH_FXP_VERSION, s->ob, wb.len);
        return;
    }
    uint32_t reqid = obr_u32(&r);
    switch (type) {
    case SSH_FXP_OPEN:
        handle_open(s, &r, reqid);
        break;
    case SSH_FXP_CLOSE: {
        sftp_handle_t *h = handle_from_req(s, &r);
        if (!h) {
            reply_status(s, reqid, SFTP_FAILURE, "invalid handle");
        } else {
            handle_close(h);
            reply_status(s, reqid, SFTP_OK, "");
        }
        break;
    }
    case SSH_FXP_READ:
        handle_read(s, &r, reqid);
        break;
    case SSH_FXP_WRITE:
        handle_write(s, &r, reqid);
        break;
    case SSH_FXP_STAT:
    case SSH_FXP_LSTAT: {
        char raw[200];
        if (!obr_path(&r, raw, sizeof(raw))) return;
        reply_stat_path(s, reqid, raw);
        break;
    }
    case SSH_FXP_FSTAT: {
        sftp_handle_t *h = handle_from_req(s, &r);
        if (!h) {
            reply_status(s, reqid, SFTP_FAILURE, "invalid handle");
            break;
        }
        reply_stat_path(s, reqid, h->path);
        break;
    }
    case SSH_FXP_SETSTAT:
    case SSH_FXP_FSETSTAT:
        /* attributes (permissions/times/truncate) are accepted but not applied */
        reply_status(s, reqid, SFTP_OK, "");
        break;
    case SSH_FXP_OPENDIR:
        handle_opendir(s, &r, reqid);
        break;
    case SSH_FXP_READDIR:
        handle_readdir(s, &r, reqid);
        break;
    case SSH_FXP_REMOVE: {
        char raw[200], path[200];
        if (!obr_path(&r, raw, sizeof(raw))) return;
        normalize_path(raw, path, sizeof(path));
        if (strcmp(path, "/") == 0 || strcmp(path, "/storage") == 0 || strcmp(path, "/apps") == 0) {
            reply_status(s, reqid, SFTP_PERMISSION_DENIED, "refusing to remove system dir");
            break;
        }
        if (unlink(path) != 0) {
            reply_status(s, reqid, errno_to_sftp(errno), "remove failed");
        } else {
            reply_status(s, reqid, SFTP_OK, "");
        }
        break;
    }
    case SSH_FXP_MKDIR: {
        char raw[200], path[200];
        if (!obr_path(&r, raw, sizeof(raw)) || r.err) return;
        normalize_path(raw, path, sizeof(path));
        if (mkdir(path, 0755) != 0) {
            reply_status(s, reqid, errno_to_sftp(errno), "mkdir failed");
        } else {
            reply_status(s, reqid, SFTP_OK, "");
        }
        break;
    }
    case SSH_FXP_RMDIR: {
        char raw[200], path[200];
        if (!obr_path(&r, raw, sizeof(raw))) return;
        normalize_path(raw, path, sizeof(path));
        if (rmdir(path) != 0) {
            reply_status(s, reqid, errno_to_sftp(errno), "rmdir failed");
        } else {
            reply_status(s, reqid, SFTP_OK, "");
        }
        break;
    }
    case SSH_FXP_REALPATH: {
        char raw[200], path[200];
        if (!obr_path(&r, raw, sizeof(raw))) return;
        normalize_path(raw, path, sizeof(path));
        reply_name_single(s, reqid, path, NULL, false);
        break;
    }
    case SSH_FXP_RENAME: {
        char r1[200], r2[200], p1[200], p2[200];
        if (!obr_path(&r, r1, sizeof(r1)) || !obr_path(&r, r2, sizeof(r2))) return;
        normalize_path(r1, p1, sizeof(p1));
        normalize_path(r2, p2, sizeof(p2));
        if (rename(p1, p2) != 0) {
            reply_status(s, reqid, errno_to_sftp(errno), "rename failed");
        } else {
            reply_status(s, reqid, SFTP_OK, "");
        }
        break;
    }
    default:
        ESP_LOGD(TAG, "unsupported SFTP packet type %u", type);
        reply_status(s, reqid, SFTP_OP_UNSUPPORTED, "unsupported operation");
        break;
    }
}

sftp_session_t *sftp_session_create(void)
{
    sftp_session_t *s = (sftp_session_t *)calloc(1, sizeof(sftp_session_t));
    if (!s) return NULL;
    s->ob = (uint8_t *)malloc(SFTP_OB_SIZE);
    s->rx = (uint8_t *)malloc(8192);
    if (!s->ob || !s->rx) {
        free(s->ob);
        free(s->rx);
        free(s);
        return NULL;
    }
    s->rx_cap = 8192;
    return s;
}

void sftp_session_destroy(sftp_session_t *s)
{
    if (!s) return;
    for (int i = 0; i < SFTP_MAX_HANDLES; i++) {
        if (s->handles[i].used) handle_close(&s->handles[i]);
    }
    free(s->ob);
    free(s->rx);
    free(s);
}

void sftp_session_input(sftp_session_t *s, const uint8_t *data, size_t len, sftp_send_fn send,
                        void *user)
{
    if (!s || !data || len == 0) return;
    s->send = send;
    s->user = user;
    if (s->rx_len + len > SFTP_RX_MAX) {
        s->rx_len = 0; /* protocol error: drop buffered garbage */
    }
    if (s->rx_len + len > s->rx_cap) {
        size_t ncap = s->rx_cap;
        while (ncap < s->rx_len + len && ncap < SFTP_RX_MAX) ncap *= 2;
        if (ncap > SFTP_RX_MAX) ncap = SFTP_RX_MAX;
        if (s->rx_len + len > ncap) return;
        uint8_t *nb = (uint8_t *)realloc(s->rx, ncap);
        if (!nb) return;
        s->rx = nb;
        s->rx_cap = ncap;
    }
    memcpy(s->rx + s->rx_len, data, len);
    s->rx_len += len;

    size_t off = 0;
    while (s->rx_len - off >= 4) {
        uint32_t plen = load_be32(s->rx + off);
        if (plen < 1 || plen > SFTP_RX_MAX - 4) {
            off = s->rx_len; /* invalid framing: discard */
            break;
        }
        if (s->rx_len - off < 4 + plen) break;
        uint8_t type = s->rx[off + 4];
        handle_packet(s, type, s->rx + off + 5, plen - 1);
        off += 4 + plen;
    }
    if (off > 0) {
        memmove(s->rx, s->rx + off, s->rx_len - off);
        s->rx_len -= off;
    }
}
