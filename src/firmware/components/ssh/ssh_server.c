/*
 * Minimal SSH-2 server for ESP32-S3.
 * Algorithms: curve25519-sha256, ecdsa-sha2-nistp256 host key,
 * aes128-ctr + hmac-sha2-256, password auth, single session channel (pty/shell/exec).
 */
#include "ssh_server.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "mbedtls/aes.h"
#include "mbedtls/base64.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

#include "auth.h"
#include "sftp_server.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "shell.h"
#include "svc.h"

static const char *TAG = "ssh";

#define SSH_VERSION "SSH-2.0-ESP32S3_1.0"
#define SSH_NVS_NS "ssh"
#define SSH_MAX_PACKET 35000
#define SSH_DEFAULT_PASSWORD "esp32s3"

/* message numbers */
#define SSH_MSG_DISCONNECT 1
#define SSH_MSG_IGNORE 2
#define SSH_MSG_UNIMPLEMENTED 3
#define SSH_MSG_DEBUG 4
#define SSH_MSG_SERVICE_REQUEST 5
#define SSH_MSG_SERVICE_ACCEPT 6
#define SSH_MSG_KEXINIT 20
#define SSH_MSG_NEWKEYS 21
#define SSH_MSG_KEX_ECDH_INIT 30
#define SSH_MSG_KEX_ECDH_REPLY 31
#define SSH_MSG_USERAUTH_REQUEST 50
#define SSH_MSG_USERAUTH_FAILURE 51
#define SSH_MSG_USERAUTH_SUCCESS 52
#define SSH_MSG_GLOBAL_REQUEST 80
#define SSH_MSG_REQUEST_FAILURE 82
#define SSH_MSG_CHANNEL_OPEN 90
#define SSH_MSG_CHANNEL_OPEN_CONFIRMATION 91
#define SSH_MSG_CHANNEL_OPEN_FAILURE 92
#define SSH_MSG_CHANNEL_WINDOW_ADJUST 93
#define SSH_MSG_CHANNEL_DATA 94
#define SSH_MSG_CHANNEL_EOF 96
#define SSH_MSG_CHANNEL_CLOSE 97
#define SSH_MSG_CHANNEL_REQUEST 98
#define SSH_MSG_CHANNEL_SUCCESS 99
#define SSH_MSG_CHANNEL_FAILURE 100

/* ------------------------------------------------------------------ */
/* byte buffers                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t *d;
    size_t len;
    size_t cap;
    bool err;
} wb_t;

static void wb_init(wb_t *b, uint8_t *mem, size_t cap)
{
    b->d = mem;
    b->len = 0;
    b->cap = cap;
    b->err = false;
}

static void wb_put(wb_t *b, const void *p, size_t n)
{
    if (b->err || b->len + n > b->cap) {
        b->err = true;
        return;
    }
    memcpy(b->d + b->len, p, n);
    b->len += n;
}

static void wb_u8(wb_t *b, uint8_t v)
{
    wb_put(b, &v, 1);
}

static void wb_u32(wb_t *b, uint32_t v)
{
    uint8_t t[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    wb_put(b, t, 4);
}

static void wb_str(wb_t *b, const void *p, size_t n)
{
    wb_u32(b, (uint32_t)n);
    wb_put(b, p, n);
}

static void wb_cstr(wb_t *b, const char *s)
{
    wb_str(b, s, strlen(s));
}

static void wb_mpint(wb_t *b, const uint8_t *bytes, size_t len)
{
    while (len > 0 && *bytes == 0) {
        bytes++;
        len--;
    }
    if (len == 0) {
        wb_u32(b, 0);
        return;
    }
    bool neg = (bytes[0] & 0x80) != 0;
    wb_u32(b, (uint32_t)(len + (neg ? 1 : 0)));
    if (neg) {
        wb_u8(b, 0);
    }
    wb_put(b, bytes, len);
}

typedef struct {
    const uint8_t *d;
    size_t len;
    size_t pos;
    bool err;
} rb_t;

static void rb_init(rb_t *r, const uint8_t *d, size_t len)
{
    r->d = d;
    r->len = len;
    r->pos = 0;
    r->err = false;
}

static uint8_t rb_u8(rb_t *r)
{
    if (r->err || r->pos + 1 > r->len) {
        r->err = true;
        return 0;
    }
    return r->d[r->pos++];
}

static uint32_t rb_u32(rb_t *r)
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

static bool rb_bytes(rb_t *r, const uint8_t **out, size_t *n)
{
    uint32_t l = rb_u32(r);
    if (r->err || l > r->len || r->pos + l > r->len) {
        r->err = true;
        return false;
    }
    *out = r->d + r->pos;
    *n = l;
    r->pos += l;
    return true;
}

static bool rb_str_copy(rb_t *r, char *dst, size_t cap)
{
    const uint8_t *p;
    size_t n;
    if (!rb_bytes(r, &p, &n)) {
        return false;
    }
    size_t c = n < cap - 1 ? n : cap - 1;
    memcpy(dst, p, c);
    dst[c] = 0;
    return true;
}

static bool namelist_has(const char *list, const char *name)
{
    size_t nl = strlen(name);
    const char *p = list;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == nl && strncmp(p, name, nl) == 0) {
            return true;
        }
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    return false;
}

static bool nl_has(const uint8_t *p, size_t n, const char *name)
{
    size_t nl = strlen(name);
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        while (j < n && p[j] != ',') {
            j++;
        }
        if (j - i == nl && memcmp(p + i, name, nl) == 0) {
            return true;
        }
        i = j + 1;
    }
    return false;
}

static bool nl_first_is(const uint8_t *p, size_t n, const char *name)
{
    size_t j = 0;
    while (j < n && p[j] != ',') {
        j++;
    }
    return j == strlen(name) && memcmp(p, name, j) == 0;
}

static void namelist_first(const char *list, char *out, size_t cap)
{
    const char *comma = strchr(list, ',');
    size_t len = comma ? (size_t)(comma - list) : strlen(list);
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(out, list, len);
    out[len] = 0;
}

/* ------------------------------------------------------------------ */
/* globals / keys / rng                                                */
/* ------------------------------------------------------------------ */

#define SSH_MAX_CLIENTS 3
typedef struct {
    bool used;
    int fd;
    TaskHandle_t task;
} ssh_client_slot_t;

static volatile bool s_stop;
static volatile bool s_running;
static int s_listen_fd = -1;
static ssh_client_slot_t s_clients[SSH_MAX_CLIENTS];
static portMUX_TYPE s_clients_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_kex_lock;
static TaskHandle_t s_task;
static int s_port = 22;

static mbedtls_entropy_context s_entropy;
static mbedtls_ctr_drbg_context s_drbg;
static bool s_rng_ready;

static mbedtls_ecp_group s_hk_grp;
static mbedtls_mpi s_hk_d;
static mbedtls_ecp_point s_hk_Q;
static bool s_hostkey_ready;
static uint8_t s_hostkey_blob[160];
static size_t s_hostkey_blob_len;
static char s_fp_hex[65];
static char s_fp_b64[64];

/* ------------------------------------------------------------------ */
/* small crypto helpers                                                */
/* ------------------------------------------------------------------ */

static void rng_init(void)
{
    if (s_rng_ready) {
        return;
    }
    mbedtls_entropy_init(&s_entropy);
    mbedtls_ctr_drbg_init(&s_drbg);
    const char *pers = "esp32s3-ssh";
    int ret = mbedtls_ctr_drbg_seed(&s_drbg, mbedtls_entropy_func, &s_entropy,
                                    (const unsigned char *)pers, strlen(pers));
    if (ret != 0) {
        ESP_LOGE(TAG, "ctr_drbg_seed failed: -0x%04x", -ret);
    }
    s_rng_ready = true;
}

static int hostkey_load_or_generate(void)
{
    rng_init();
    if (s_hostkey_ready) {
        return 0;
    }
    mbedtls_ecp_group_init(&s_hk_grp);
    mbedtls_mpi_init(&s_hk_d);
    mbedtls_ecp_point_init(&s_hk_Q);
    if (mbedtls_ecp_group_load(&s_hk_grp, MBEDTLS_ECP_DP_SECP256R1) != 0) {
        ESP_LOGE(TAG, "load SECP256R1 group failed");
        return -1;
    }
    bool loaded = false;
    uint8_t blob[97];
    uint8_t qbuf[65];
    nvs_handle_t h;
    size_t blen = sizeof(blob);
    if (nvs_open(SSH_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "eckey", blob, &blen) == ESP_OK && blen == sizeof(blob)) {
            nvs_close(h);
            if (mbedtls_mpi_read_binary(&s_hk_d, blob, 32) == 0 &&
                mbedtls_ecp_point_read_binary(&s_hk_grp, &s_hk_Q, blob + 32, 65) == 0) {
                loaded = true;
                ESP_LOGI(TAG, "host key loaded from NVS");
            }
        } else {
            nvs_close(h);
        }
    }
    if (!loaded) {
        int ret = mbedtls_ecp_gen_keypair(&s_hk_grp, &s_hk_d, &s_hk_Q, mbedtls_ctr_drbg_random,
                                          &s_drbg);
        if (ret != 0) {
            ESP_LOGE(TAG, "host key gen failed: -0x%04x", -ret);
            return -1;
        }
        if (mbedtls_mpi_write_binary(&s_hk_d, blob, 32) != 0) {
            return -1;
        }
        size_t qlen = 0;
        if (mbedtls_ecp_point_write_binary(&s_hk_grp, &s_hk_Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &qlen,
                                           blob + 32, 65) != 0 ||
            qlen != 65) {
            return -1;
        }
        if (nvs_open(SSH_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_blob(h, "eckey", blob, sizeof(blob));
            nvs_commit(h);
            nvs_close(h);
        }
        ESP_LOGI(TAG, "new host key generated and saved to NVS");
    }
    size_t qlen = 0;
    if (mbedtls_ecp_point_write_binary(&s_hk_grp, &s_hk_Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &qlen, qbuf,
                                       65) != 0 ||
        qlen != 65) {
        return -1;
    }
    s_hostkey_ready = true;

    /* build K_S host key blob: string "ecdsa-sha2-nistp256", string "nistp256", string Q */
    wb_t wb;
    wb_init(&wb, s_hostkey_blob, sizeof(s_hostkey_blob));
    wb_cstr(&wb, "ecdsa-sha2-nistp256");
    wb_cstr(&wb, "nistp256");
    wb_str(&wb, qbuf, 65);
    if (wb.err) {
        return -1;
    }
    s_hostkey_blob_len = wb.len;

    /* fingerprint SHA256(K_S) */
    uint8_t digest[32];
    mbedtls_sha256(s_hostkey_blob, s_hostkey_blob_len, digest, 0);
    for (int i = 0; i < 32; i++) {
        snprintf(s_fp_hex + i * 2, 3, "%02x", digest[i]);
    }
    size_t olen = 0;
    unsigned char b64[64];
    if (mbedtls_base64_encode(b64, sizeof(b64), &olen, digest, 32) == 0) {
        while (olen > 0 && b64[olen - 1] == '=') {
            olen--;
        }
        memcpy(s_fp_b64, b64, olen);
        s_fp_b64[olen] = 0;
    }
    return 0;
}

const char *ssh_fingerprint_hex(void)
{
    return s_fp_hex;
}

const char *ssh_fingerprint_base64(void)
{
    return s_fp_b64;
}

/* Authentication is handled by the multi-user `auth` component (NVS ns "auth").
 * These wrappers kept for the `passwd`/`ssh status` commands operate on user "admin". */
esp_err_t ssh_set_password(const char *pw)
{
    return auth_set_password("admin", pw);
}

bool ssh_verify_password(const char *pw)
{
    return auth_check("admin", pw, NULL) == 0;
}

bool ssh_has_custom_password(void)
{
    return !auth_is_default_admin_password();
}

int ssh_get_port(void)
{
    return s_port;
}

esp_err_t ssh_set_port(int port)
{
    if (port <= 0 || port > 65535) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(SSH_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u16(h, "port", (uint16_t)port);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        s_port = port;
    }
    return err;
}

/* ------------------------------------------------------------------ */
/* connection state                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    bool active;
    mbedtls_aes_context aes;
    uint8_t iv[16];
    uint8_t mac_key[32];
} ssh_cipher_t;

#define SSH_MAX_EXTRA_CHANNELS 4
typedef struct {
    bool used;
    uint32_t local_channel; /* 1..SSH_MAX_EXTRA_CHANNELS (main shell channel is 0) */
    uint32_t remote_channel;
    uint32_t remote_window;
    uint32_t remote_maxpacket;
    void *sftp; /* sftp_session_t* when subsystem "sftp" was requested on this channel */
    bool shell; /* interactive shell requested on this extra channel */
    bool pty;
    char cwd[SHELL_PATH_MAX];
    char line[256];
    size_t llen;
} ssh_extra_chan_t;

typedef struct {
    int fd;
    uint32_t tx_seq;
    uint32_t rx_seq;
    ssh_cipher_t tx;
    ssh_cipher_t rx;

    char client_ver[256];
    char username[32];
    int role;
    uint8_t i_c[4096];
    size_t i_c_len;
    uint8_t i_s[512];
    size_t i_s_len;

    uint32_t remote_channel;
    uint32_t remote_window;
    uint32_t remote_maxpacket;
    bool channel_open;
    bool pty;
    bool shell_active;
    bool exit_requested;
    int cursor;
    int esc_state;
    char esc_buf[8];
    int esc_len;
    char hist[16][192];
    int hist_count;
    int hist_pos;
    char hist_save[192];
    ssh_extra_chan_t extra[SSH_MAX_EXTRA_CHANNELS];

    uint8_t rx_pkt[SSH_MAX_PACKET + 64];
    uint8_t tx_pkt[SSH_MAX_PACKET + 160];
} ssh_conn_t;

static inline uint32_t load_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline void store_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void cipher_reset(ssh_cipher_t *cc)
{
    if (cc->active) {
        mbedtls_aes_free(&cc->aes);
    }
    memset(cc, 0, sizeof(*cc));
}

static void cipher_activate(ssh_cipher_t *cc, const uint8_t *key, const uint8_t *iv,
                            const uint8_t *mackey)
{
    memset(cc, 0, sizeof(*cc));
    mbedtls_aes_init(&cc->aes);
    mbedtls_aes_setkey_enc(&cc->aes, key, 128);
    memcpy(cc->iv, iv, 16);
    memcpy(cc->mac_key, mackey, 32);
    cc->active = true;
}

static void ctr_crypt(ssh_cipher_t *cc, uint8_t *data, size_t len)
{
    uint8_t stream_block[16] = {0};
    size_t nc_off = 0;
    mbedtls_aes_crypt_ctr(&cc->aes, len, &nc_off, cc->iv, stream_block, data, data);
}

static int hmac_two(const uint8_t key[32], const uint8_t *a, size_t alen, const uint8_t *b,
                    size_t blen, uint8_t out[32])
{
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    int ret = mbedtls_md_setup(&ctx, md, 1);
    if (ret == 0) {
        ret = mbedtls_md_hmac_starts(&ctx, key, 32);
    }
    if (ret == 0) {
        ret = mbedtls_md_hmac_update(&ctx, a, alen);
    }
    if (ret == 0) {
        ret = mbedtls_md_hmac_update(&ctx, b, blen);
    }
    if (ret == 0) {
        ret = mbedtls_md_hmac_finish(&ctx, out);
    }
    mbedtls_md_free(&ctx);
    return ret;
}

static int read_exact(ssh_conn_t *c, uint8_t *buf, size_t len, int timeout_ms)
{
    size_t got = 0;
    int64_t start = esp_timer_get_time();
    while (got < len) {
        if (s_stop) {
            return -2;
        }
        int r = recv(c->fd, buf + got, len - got, 0);
        if (r > 0) {
            got += r;
            continue;
        }
        if (r == 0) {
            return -1;
        }
        int e = errno;
        if (e == EAGAIN || e == EWOULDBLOCK || e == EINTR) {
            if ((esp_timer_get_time() - start) / 1000 > timeout_ms) {
                return -3;
            }
            continue;
        }
        return -4;
    }
    return 0;
}

static int send_all(ssh_conn_t *c, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    int64_t start = esp_timer_get_time();
    while (sent < len) {
        int r = send(c->fd, buf + sent, len - sent, 0);
        if (r > 0) {
            sent += r;
            continue;
        }
        int e = errno;
        if (r < 0 && (e == EAGAIN || e == EWOULDBLOCK || e == EINTR)) {
            if ((esp_timer_get_time() - start) / 1000 > 5000) {
                return -1;
            }
            vTaskDelay(1);
            continue;
        }
        return -1;
    }
    return 0;
}

static int ssh_send_packet(ssh_conn_t *c, const uint8_t *payload, size_t len)
{
    if (len == 0 || len > SSH_MAX_PACKET - 64) {
        return -1;
    }
    size_t block = c->tx.active ? 16 : 8;
    size_t padlen = block - ((4 + 1 + len) % block);
    if (padlen < 4) {
        padlen += block;
    }
    size_t pkt_len = 1 + len + padlen;
    uint8_t *buf = c->tx_pkt;
    store_be32(buf, (uint32_t)pkt_len);
    buf[4] = (uint8_t)padlen;
    memcpy(buf + 5, payload, len);
    esp_fill_random(buf + 5 + len, padlen);
    size_t total = 4 + pkt_len;
    if (c->tx.active) {
        uint8_t seqbuf[4];
        store_be32(seqbuf, c->tx_seq);
        uint8_t mac[32];
        if (hmac_two(c->tx.mac_key, seqbuf, 4, buf, total, mac) != 0) {
            return -1;
        }
        /* the whole packet including packet_length is encrypted */
        ctr_crypt(&c->tx, buf, total);
        memcpy(buf + total, mac, 32);
        total += 32;
    }
    int rc = send_all(c, buf, total);
    c->tx_seq++;
    return rc;
}

static int ssh_recv_packet(ssh_conn_t *c, uint8_t **payload, size_t *plen, int timeout_ms)
{
    uint8_t *buf = c->rx_pkt;
    uint32_t pkt_len;
    if (c->rx.active) {
        /* whole packet including packet_length is encrypted; total length is
         * a multiple of the 16-byte cipher block size */
        uint8_t blk[16];
        if (read_exact(c, blk, 16, timeout_ms) != 0) {
            return -1;
        }
        ctr_crypt(&c->rx, blk, 16);
        pkt_len = load_be32(blk);
        if (pkt_len < 12 || pkt_len > SSH_MAX_PACKET) {
            ESP_LOGE(TAG, "bad packet length %lu", (unsigned long)pkt_len);
            return -10;
        }
        memcpy(buf, blk, 16);
        size_t rest = 4 + pkt_len - 16;
        if (read_exact(c, buf + 16, rest, timeout_ms) != 0) {
            return -1;
        }
        ctr_crypt(&c->rx, buf + 16, rest);
        uint8_t mac_in[32], mac_calc[32], seqbuf[4];
        store_be32(seqbuf, c->rx_seq);
        if (hmac_two(c->rx.mac_key, seqbuf, 4, buf, 4 + pkt_len, mac_calc) != 0) {
            return -1;
        }
        if (read_exact(c, mac_in, 32, timeout_ms) != 0) {
            return -1;
        }
        uint8_t diff = 0;
        for (int i = 0; i < 32; i++) {
            diff |= mac_in[i] ^ mac_calc[i];
        }
        if (diff != 0) {
            ESP_LOGE(TAG, "MAC verification failed");
            return -11;
        }
    } else {
        if (read_exact(c, buf, 4, timeout_ms) != 0) {
            return -1;
        }
        pkt_len = load_be32(buf);
        if (pkt_len < 2 || pkt_len > SSH_MAX_PACKET) {
            ESP_LOGE(TAG, "bad packet length %lu", (unsigned long)pkt_len);
            return -10;
        }
        if (read_exact(c, buf + 4, pkt_len, timeout_ms) != 0) {
            return -1;
        }
    }
    c->rx_seq++;
    uint8_t pad = buf[4];
    if (pad < 4 || (size_t)pad + 1 > pkt_len) {
        return -12;
    }
    *payload = buf + 5;
    *plen = pkt_len - 1 - pad;
    return 0;
}

/* ------------------------------------------------------------------ */
/* handshake                                                           */
/* ------------------------------------------------------------------ */

static void sha_update_str(mbedtls_sha256_context *ctx, const void *p, size_t n)
{
    uint8_t hdr[4];
    store_be32(hdr, (uint32_t)n);
    mbedtls_sha256_update(ctx, hdr, 4);
    mbedtls_sha256_update(ctx, (const uint8_t *)p, n);
}

static void kdf(const uint8_t *k_mpint, size_t k_len, const uint8_t H[32], char letter,
                const uint8_t sid[32], uint8_t *out, size_t out_len)
{
    uint8_t d[32];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, k_mpint, k_len);
    mbedtls_sha256_update(&ctx, H, 32);
    mbedtls_sha256_update(&ctx, (const uint8_t *)&letter, 1);
    mbedtls_sha256_update(&ctx, sid, 32);
    mbedtls_sha256_finish(&ctx, d);
    mbedtls_sha256_free(&ctx);
    memcpy(out, d, out_len);
}

static void send_disconnect(ssh_conn_t *c, uint32_t reason, const char *desc)
{
    uint8_t buf[160];
    wb_t wb;
    wb_init(&wb, buf, sizeof(buf));
    wb_u8(&wb, SSH_MSG_DISCONNECT);
    wb_u32(&wb, reason);
    wb_cstr(&wb, desc);
    wb_cstr(&wb, "");
    ssh_send_packet(c, buf, wb.len);
}

static int read_client_version(ssh_conn_t *c)
{
    size_t n = 0;
    int64_t start = esp_timer_get_time();
    while (n < 250) {
        uint8_t ch;
        int r = recv(c->fd, &ch, 1, 0);
        if (r == 1) {
            if (ch == '\n') {
                c->client_ver[n] = 0;
                if (n > 0 && c->client_ver[n - 1] == '\r') {
                    c->client_ver[--n] = 0;
                }
                if (strncmp(c->client_ver, "SSH-", 4) == 0 && strncmp(c->client_ver, "SSH-1.99", 8) != 0) {
                    return 0;
                }
                if (strncmp(c->client_ver, "SSH-1.99", 8) == 0) {
                    return 0;
                }
                n = 0;
                continue;
            }
            c->client_ver[n++] = (char)ch;
        } else if (r < 0) {
            int e = errno;
            if (e == EAGAIN || e == EWOULDBLOCK || e == EINTR) {
                if (s_stop) {
                    return -2;
                }
                if ((esp_timer_get_time() - start) / 1000 > 15000) {
                    return -3;
                }
                continue;
            }
            return -1;
        } else {
            return -1;
        }
    }
    return -4;
}

/* DER: SEQUENCE { INTEGER r, INTEGER s } */
static int der_parse_sig(const uint8_t *der, size_t derlen, const uint8_t **r, size_t *rlen,
                         const uint8_t **s, size_t *slen)
{
    size_t i = 0;
    if (derlen < 8 || der[i++] != 0x30) {
        return -1;
    }
    size_t seq_len = der[i++];
    if (seq_len & 0x80) {
        int nb = seq_len & 0x7f;
        if (nb == 0 || nb > 2 || i + nb > derlen) {
            return -1;
        }
        seq_len = 0;
        while (nb--) {
            seq_len = (seq_len << 8) | der[i++];
        }
    }
    if (i + seq_len > derlen) {
        return -1;
    }
    if (der[i++] != 0x02 || i >= derlen) {
        return -1;
    }
    size_t l1 = der[i++];
    if (l1 & 0x80) {
        return -1;
    }
    if (i + l1 > derlen) {
        return -1;
    }
    *r = der + i;
    *rlen = l1;
    i += l1;
    if (der[i++] != 0x02 || i >= derlen) {
        return -1;
    }
    size_t l2 = der[i++];
    if (l2 & 0x80) {
        return -1;
    }
    if (i + l2 > derlen) {
        return -1;
    }
    *s = der + i;
    *slen = l2;
    return 0;
}

static int ssh_do_handshake(ssh_conn_t *c)
{
    int ret;
    /* 1. version exchange */
    const char *vs = SSH_VERSION;
    if (send_all(c, (const uint8_t *)vs, strlen(vs)) != 0 ||
        send_all(c, (const uint8_t *)"\r\n", 2) != 0) {
        return -1;
    }
    if (read_client_version(c) != 0) {
        ESP_LOGW(TAG, "client version exchange failed");
        return -1;
    }
    ESP_LOGI(TAG, "client version: %s", c->client_ver);

    /* 2. our KEXINIT */
    wb_t wb;
    wb_init(&wb, c->i_s, sizeof(c->i_s));
    wb_u8(&wb, SSH_MSG_KEXINIT);
    uint8_t cookie[16];
    esp_fill_random(cookie, 16);
    wb_put(&wb, cookie, 16);
    wb_cstr(&wb, "curve25519-sha256,curve25519-sha256@libssh.org");
    wb_cstr(&wb, "ecdsa-sha2-nistp256");
    wb_cstr(&wb, "aes128-ctr");
    wb_cstr(&wb, "aes128-ctr");
    wb_cstr(&wb, "hmac-sha2-256");
    wb_cstr(&wb, "hmac-sha2-256");
    wb_cstr(&wb, "none");
    wb_cstr(&wb, "none");
    wb_cstr(&wb, "");
    wb_cstr(&wb, "");
    wb_u8(&wb, 0);
    wb_u32(&wb, 0);
    if (wb.err) {
        return -1;
    }
    c->i_s_len = wb.len;
    if (ssh_send_packet(c, c->i_s, c->i_s_len) != 0) {
        return -1;
    }

    /* 3. client KEXINIT */
    uint8_t *pl;
    size_t plen;
    bool skip_guess = false;
    for (;;) {
        if ((ret = ssh_recv_packet(c, &pl, &plen, 15000)) != 0) {
            return -1;
        }
        if (plen >= 1 && (pl[0] == SSH_MSG_IGNORE || pl[0] == SSH_MSG_DEBUG)) {
            continue;
        }
        if (plen < 1 || pl[0] != SSH_MSG_KEXINIT) {
            ESP_LOGW(TAG, "expected KEXINIT, got %d", plen ? pl[0] : -1);
            return -1;
        }
        break;
    }
    if (plen > sizeof(c->i_c)) {
        ESP_LOGE(TAG, "client KEXINIT too large: %u", (unsigned)plen);
        return -1;
    }
    memcpy(c->i_c, pl, plen);
    c->i_c_len = plen;

    rb_t rb;
    rb_init(&rb, c->i_c, c->i_c_len);
    rb_u8(&rb); /* msg */
    for (int i = 0; i < 16; i++) {
        rb_u8(&rb);
    }
    const uint8_t *n_kex = NULL, *n_host = NULL, *n_enc_c2s = NULL, *n_enc_s2c = NULL,
                  *n_mac_c2s = NULL, *n_mac_s2c = NULL, *n_comp_c2s = NULL, *n_comp_s2c = NULL,
                  *n_lang1 = NULL, *n_lang2 = NULL;
    size_t l_kex = 0, l_host = 0, l_enc_c2s = 0, l_enc_s2c = 0, l_mac_c2s = 0, l_mac_s2c = 0,
           l_comp_c2s = 0, l_comp_s2c = 0, l_lang1 = 0, l_lang2 = 0;
    rb_bytes(&rb, &n_kex, &l_kex);
    rb_bytes(&rb, &n_host, &l_host);
    rb_bytes(&rb, &n_enc_c2s, &l_enc_c2s);
    rb_bytes(&rb, &n_enc_s2c, &l_enc_s2c);
    rb_bytes(&rb, &n_mac_c2s, &l_mac_c2s);
    rb_bytes(&rb, &n_mac_s2c, &l_mac_s2c);
    rb_bytes(&rb, &n_comp_c2s, &l_comp_c2s);
    rb_bytes(&rb, &n_comp_s2c, &l_comp_s2c);
    rb_bytes(&rb, &n_lang1, &l_lang1);
    rb_bytes(&rb, &n_lang2, &l_lang2);
    uint8_t follows = rb_u8(&rb);
    rb_u32(&rb);
    if (rb.err) {
        return -1;
    }
    bool kex_ok = nl_has(n_kex, l_kex, "curve25519-sha256") ||
                  nl_has(n_kex, l_kex, "curve25519-sha256@libssh.org");
    bool ok = kex_ok && nl_has(n_host, l_host, "ecdsa-sha2-nistp256") &&
              nl_has(n_enc_c2s, l_enc_c2s, "aes128-ctr") && nl_has(n_enc_s2c, l_enc_s2c, "aes128-ctr") &&
              nl_has(n_mac_c2s, l_mac_c2s, "hmac-sha2-256") &&
              nl_has(n_mac_s2c, l_mac_s2c, "hmac-sha2-256") &&
              nl_has(n_comp_c2s, l_comp_c2s, "none") && nl_has(n_comp_s2c, l_comp_s2c, "none");
    if (!ok) {
        ESP_LOGE(TAG, "no common algorithms (kex=%d hostkey=%d enc=%d/%d mac=%d/%d comp=%d/%d)",
                 kex_ok, (int)nl_has(n_host, l_host, "ecdsa-sha2-nistp256"),
                 (int)nl_has(n_enc_c2s, l_enc_c2s, "aes128-ctr"),
                 (int)nl_has(n_enc_s2c, l_enc_s2c, "aes128-ctr"),
                 (int)nl_has(n_mac_c2s, l_mac_c2s, "hmac-sha2-256"),
                 (int)nl_has(n_mac_s2c, l_mac_s2c, "hmac-sha2-256"),
                 (int)nl_has(n_comp_c2s, l_comp_c2s, "none"),
                 (int)nl_has(n_comp_s2c, l_comp_s2c, "none"));
        send_disconnect(c, 3, "no matching algorithms");
        return -1;
    }
    if (follows) {
        bool kex_first_ok = nl_first_is(n_kex, l_kex, "curve25519-sha256") ||
                            nl_first_is(n_kex, l_kex, "curve25519-sha256@libssh.org");
        bool host_first_ok = nl_first_is(n_host, l_host, "ecdsa-sha2-nistp256");
        if (!(kex_first_ok && host_first_ok)) {
            skip_guess = true;
        }
    }

    /* 4. KEX_ECDH_INIT */
    if (skip_guess) {
        if ((ret = ssh_recv_packet(c, &pl, &plen, 5000)) != 0) {
            return -1;
        }
    }
    for (;;) {
        if ((ret = ssh_recv_packet(c, &pl, &plen, 15000)) != 0) {
            ESP_LOGW(TAG, "waiting KEX_ECDH_INIT failed: %d", ret);
            return -1;
        }
        if (plen >= 1 && (pl[0] == SSH_MSG_IGNORE || pl[0] == SSH_MSG_DEBUG)) {
            continue;
        }
        if (plen < 1 || pl[0] != SSH_MSG_KEX_ECDH_INIT) {
            ESP_LOGW(TAG, "expected KEX_ECDH_INIT(30), got %d", plen ? pl[0] : -1);
            return -1;
        }
        break;
    }
    rb_init(&rb, pl + 1, plen - 1);
    const uint8_t *qc;
    size_t qc_len;
    if (!rb_bytes(&rb, &qc, &qc_len) || qc_len != 32) {
        ESP_LOGE(TAG, "bad Q_C");
        return -1;
    }

    /* 5. X25519 */
    mbedtls_ecp_group grp;
    mbedtls_mpi d;
    mbedtls_ecp_point Q, Qc;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);
    mbedtls_ecp_point_init(&Qc);
    uint8_t qs[32];
    uint8_t k_mpint[40];
    size_t k_mpint_len = 0;
    int rc = -1;
    int xstep = 0, xret = 0;
    do {
        xstep = 1;
        xret = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519);
        if (xret != 0) {
            break;
        }
        xstep = 2;
        xret = mbedtls_ecp_gen_keypair(&grp, &d, &Q, mbedtls_ctr_drbg_random, &s_drbg);
        if (xret != 0) {
            break;
        }
        size_t olen = 0;
        xstep = 3;
        xret = mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, qs, 32);
        if (xret != 0 || olen != 32) {
            break;
        }
        xstep = 4;
        xret = mbedtls_ecp_point_read_binary(&grp, &Qc, qc, 32);
        if (xret != 0) {
            break;
        }
        mbedtls_mpi zz;
        mbedtls_mpi_init(&zz);
        xstep = 5;
        xret = mbedtls_ecdh_compute_shared(&grp, &zz, &Qc, &d, mbedtls_ctr_drbg_random, &s_drbg);
        if (xret != 0) {
            mbedtls_mpi_free(&zz);
            break;
        }
        /* RFC 8731 / OpenSSH convention: the raw 32-byte X25519 output is used
         * as a big-endian byte string for the mpint K. mbedtls stores the
         * field element as an integer, so export it little-endian first. */
        uint8_t zraw[32];
        xstep = 6;
        xret = mbedtls_mpi_write_binary_le(&zz, zraw, 32);
        if (xret != 0) {
            mbedtls_mpi_free(&zz);
            break;
        }
        mbedtls_mpi_free(&zz);
        wb_t kwb;
        wb_init(&kwb, k_mpint, sizeof(k_mpint));
        wb_mpint(&kwb, zraw, 32);
        if (kwb.err) {
            break;
        }
        k_mpint_len = kwb.len;
        rc = 0;
    } while (0);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_point_free(&Qc);
    mbedtls_ecp_group_free(&grp);
    if (rc != 0) {
        ESP_LOGE(TAG, "X25519 failed at step %d ret -0x%04x", xstep, -xret);
        return -1;
    }

    /* 6. exchange hash H */
    uint8_t H[32];
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    sha_update_str(&sha, c->client_ver, strlen(c->client_ver));
    sha_update_str(&sha, vs, strlen(vs));
    sha_update_str(&sha, c->i_c, c->i_c_len);
    sha_update_str(&sha, c->i_s, c->i_s_len);
    sha_update_str(&sha, s_hostkey_blob, s_hostkey_blob_len);
    sha_update_str(&sha, qc, 32);
    sha_update_str(&sha, qs, 32);
    mbedtls_sha256_update(&sha, k_mpint, k_mpint_len);
    mbedtls_sha256_finish(&sha, H);
    mbedtls_sha256_free(&sha);

    /* 7. sign H: ECDSA-SHA2-NISTP256 signs SHA256(H) */
    uint8_t h_digest[32];
    mbedtls_sha256(H, 32, h_digest, 0);
    mbedtls_mpi sig_r, sig_s;
    mbedtls_mpi_init(&sig_r);
    mbedtls_mpi_init(&sig_s);
    int sret = mbedtls_ecdsa_sign(&s_hk_grp, &sig_r, &sig_s, &s_hk_d, h_digest, 32,
                                  mbedtls_ctr_drbg_random, &s_drbg);
    if (sret != 0) {
        mbedtls_mpi_free(&sig_r);
        mbedtls_mpi_free(&sig_s);
        ESP_LOGE(TAG, "ECDSA sign failed: -0x%04x", -sret);
        return -1;
    }
    uint8_t rbuf[33], sbuf[33];
    size_t rlen = mbedtls_mpi_size(&sig_r);
    size_t slen = mbedtls_mpi_size(&sig_s);
    if (rlen == 0 || rlen > 33 || slen == 0 || slen > 33 ||
        mbedtls_mpi_write_binary(&sig_r, rbuf, rlen) != 0 ||
        mbedtls_mpi_write_binary(&sig_s, sbuf, slen) != 0) {
        mbedtls_mpi_free(&sig_r);
        mbedtls_mpi_free(&sig_s);
        return -1;
    }
    mbedtls_mpi_free(&sig_r);
    mbedtls_mpi_free(&sig_s);
    /* inner signature blob: mpint r || mpint s; outer: string algorithm || string inner */
    uint8_t inner[160];
    wb_t iwb;
    wb_init(&iwb, inner, sizeof(inner));
    wb_mpint(&iwb, rbuf, rlen);
    wb_mpint(&iwb, sbuf, slen);
    if (iwb.err) {
        return -1;
    }
    uint8_t sig_blob[200];
    wb_t swb;
    wb_init(&swb, sig_blob, sizeof(sig_blob));
    wb_cstr(&swb, "ecdsa-sha2-nistp256");
    wb_str(&swb, inner, iwb.len);
    if (swb.err) {
        return -1;
    }

    /* 8. KEX_ECDH_REPLY */
    uint8_t reply[600];
    wb_t rwb;
    wb_init(&rwb, reply, sizeof(reply));
    wb_u8(&rwb, SSH_MSG_KEX_ECDH_REPLY);
    wb_str(&rwb, s_hostkey_blob, s_hostkey_blob_len);
    wb_str(&rwb, qs, 32);
    wb_str(&rwb, sig_blob, swb.len);
    if (rwb.err || ssh_send_packet(c, reply, rwb.len) != 0) {
        return -1;
    }

    /* 9. NEWKEYS */
    uint8_t nk = SSH_MSG_NEWKEYS;
    if (ssh_send_packet(c, &nk, 1) != 0) {
        return -1;
    }

    /* 10. derive and activate tx keys */
    const uint8_t *sid = H;
    uint8_t iv_c2s[16], iv_s2c[16], key_c2s[16], key_s2c[16], mac_c2s_k[32], mac_s2c_k[32];
    kdf(k_mpint, k_mpint_len, H, 'A', sid, iv_c2s, 16);
    kdf(k_mpint, k_mpint_len, H, 'B', sid, iv_s2c, 16);
    kdf(k_mpint, k_mpint_len, H, 'C', sid, key_c2s, 16);
    kdf(k_mpint, k_mpint_len, H, 'D', sid, key_s2c, 16);
    kdf(k_mpint, k_mpint_len, H, 'F', sid, mac_s2c_k, 32);
    kdf(k_mpint, k_mpint_len, H, 'E', sid, mac_c2s_k, 32);
    cipher_activate(&c->tx, key_s2c, iv_s2c, mac_s2c_k);

    /* 11. client NEWKEYS (still under old keys) */
    for (;;) {
        if ((ret = ssh_recv_packet(c, &pl, &plen, 15000)) != 0) {
            ESP_LOGW(TAG, "waiting NEWKEYS failed: %d", ret);
            return -1;
        }
        if (plen >= 1 && (pl[0] == SSH_MSG_IGNORE || pl[0] == SSH_MSG_DEBUG)) {
            continue;
        }
        if (plen < 1 || pl[0] != SSH_MSG_NEWKEYS) {
            ESP_LOGW(TAG, "expected NEWKEYS(21), got %d", plen ? pl[0] : -1);
            return -1;
        }
        break;
    }
    cipher_activate(&c->rx, key_c2s, iv_c2s, mac_c2s_k);
    ESP_LOGI(TAG, "key exchange complete");
    return 0;
}

/* ------------------------------------------------------------------ */
/* authentication                                                      */
/* ------------------------------------------------------------------ */

static int send_userauth_failure(ssh_conn_t *c)
{
    uint8_t buf[64];
    wb_t wb;
    wb_init(&wb, buf, sizeof(buf));
    wb_u8(&wb, SSH_MSG_USERAUTH_FAILURE);
    wb_cstr(&wb, "password");
    wb_u8(&wb, 0);
    return ssh_send_packet(c, buf, wb.len);
}

static int ssh_do_auth(ssh_conn_t *c)
{
    uint8_t *pl;
    size_t plen;
    for (;;) {
        int ret = ssh_recv_packet(c, &pl, &plen, 30000);
        if (ret != 0) {
            return -1;
        }
        if (plen < 1) {
            continue;
        }
        uint8_t msg = pl[0];
        if (msg == SSH_MSG_IGNORE || msg == SSH_MSG_DEBUG) {
            continue;
        }
        if (msg == SSH_MSG_DISCONNECT) {
            return -1;
        }
        if (msg == SSH_MSG_SERVICE_REQUEST) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            char svc[64] = "";
            rb_str_copy(&rb, svc, sizeof(svc));
            if (rb.err || strcmp(svc, "ssh-userauth") != 0) {
                send_disconnect(c, 7, "service not available");
                return -1;
            }
            uint8_t buf[64];
            wb_t wb;
            wb_init(&wb, buf, sizeof(buf));
            wb_u8(&wb, SSH_MSG_SERVICE_ACCEPT);
            wb_cstr(&wb, "ssh-userauth");
            if (ssh_send_packet(c, buf, wb.len) != 0) {
                return -1;
            }
            continue;
        }
        if (msg == SSH_MSG_USERAUTH_REQUEST) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            char user[64] = "", service[64] = "", method[32] = "";
            rb_str_copy(&rb, user, sizeof(user));
            rb_str_copy(&rb, service, sizeof(service));
            rb_str_copy(&rb, method, sizeof(method));
            if (rb.err) {
                return -1;
            }
            if (strcmp(method, "password") == 0) {
                uint8_t change = rb_u8(&rb);
                const uint8_t *pw;
                size_t pwlen;
                if (!rb_bytes(&rb, &pw, &pwlen) || rb.err || change != 0) {
                    return -1;
                }
                char pwbuf[128];
                size_t clen = pwlen < sizeof(pwbuf) - 1 ? pwlen : sizeof(pwbuf) - 1;
                memcpy(pwbuf, pw, clen);
                pwbuf[clen] = 0;
                int role = AUTH_ROLE_USER;
                if (auth_check(user, pwbuf, &role) == 0) {
                    strlcpy(c->username, user, sizeof(c->username));
                    c->role = role;
                    uint8_t ok = SSH_MSG_USERAUTH_SUCCESS;
                    ESP_LOGI(TAG, "user '%s' (%s) authenticated", user, auth_role_name(role));
                    return ssh_send_packet(c, &ok, 1);
                }
                ESP_LOGW(TAG, "password auth failed for user '%s'", user);
            }
            if (send_userauth_failure(c) != 0) {
                return -1;
            }
            continue;
        }
        if (msg == SSH_MSG_CHANNEL_OPEN) {
            send_disconnect(c, 2, "auth required");
            return -1;
        }
    }
}

/* ------------------------------------------------------------------ */
/* connection protocol                                                 */
/* ------------------------------------------------------------------ */

static void ssh_ctx_write(shell_ctx_t *ctx, const char *data, size_t len);

static void ssh_channel_send(ssh_conn_t *c, uint32_t remote_channel, uint32_t *window,
                             uint32_t maxpacket, const uint8_t *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > 2048) {
            chunk = 2048;
        }
        if (maxpacket && chunk > maxpacket) {
            chunk = maxpacket;
        }
        if (chunk > *window) {
            chunk = *window;
        }
        if (chunk == 0) {
            break; /* remote window exhausted: drop remaining */
        }
        uint8_t buf[8 + 2 + 2048 + 32];
        wb_t wb;
        wb_init(&wb, buf, sizeof(buf));
        wb_u8(&wb, SSH_MSG_CHANNEL_DATA);
        wb_u32(&wb, remote_channel);
        wb_str(&wb, data + sent, chunk);
        if (wb.err || ssh_send_packet(c, buf, wb.len) != 0) {
            break;
        }
        *window -= (uint32_t)chunk;
        sent += chunk;
    }
}

static void ssh_channel_data(ssh_conn_t *c, const uint8_t *data, size_t len)
{
    if (!c->channel_open) {
        return;
    }
    ssh_channel_send(c, c->remote_channel, &c->remote_window, c->remote_maxpacket, data, len);
}

/* Terminal output must use CRLF: the client side of an SSH pty is in raw mode,
 * where a bare '\n' moves down without returning to column 0. */
static void ssh_convert_crlf(shell_ctx_t *ctx, const char *data, size_t len,
                             void (*send)(shell_ctx_t *, const char *, size_t))
{
    char out[1024];
    size_t o = 0;
    char prev = 0;
    for (size_t i = 0; i < len; i++) {
        char ch = data[i];
        if (ch == '\n' && prev != '\r') {
            if (o + 2 > sizeof(out)) {
                send(ctx, out, o);
                o = 0;
            }
            out[o++] = '\r';
            out[o++] = '\n';
        } else {
            if (o + 1 > sizeof(out)) {
                send(ctx, out, o);
                o = 0;
            }
            out[o++] = ch;
        }
        prev = ch;
    }
    if (o) {
        send(ctx, out, o);
    }
}

static void ssh_ctx_write_raw(shell_ctx_t *ctx, const char *data, size_t len)
{
    ssh_conn_t *c = (ssh_conn_t *)ctx->user;
    if (c) {
        ssh_channel_data(c, (const uint8_t *)data, len);
    }
}

static void ssh_ctx_write(shell_ctx_t *ctx, const char *data, size_t len)
{
    ssh_convert_crlf(ctx, data, len, ssh_ctx_write_raw);
}

/* output context for exec channels opened while the interactive shell is active
 * (e.g. FinalShell's server monitor runs exec commands on extra session channels) */
typedef struct {
    ssh_conn_t *c;
    uint32_t remote_channel;
    uint32_t window;
    uint32_t maxpacket;
} ssh_extra_ctx_t;

static void ssh_extra_write_raw(shell_ctx_t *ctx, const char *data, size_t len)
{
    ssh_extra_ctx_t *o = (ssh_extra_ctx_t *)ctx->user;
    if (o && o->c) {
        ssh_channel_send(o->c, o->remote_channel, &o->window, o->maxpacket, (const uint8_t *)data, len);
    }
}

static void ssh_extra_write(shell_ctx_t *ctx, const char *data, size_t len)
{
    ssh_convert_crlf(ctx, data, len, ssh_extra_write_raw);
}

static void ssh_puts(ssh_conn_t *c, const char *s)
{
    ssh_channel_data(c, (const uint8_t *)s, strlen(s));
}

static int send_channel_simple_to(ssh_conn_t *c, uint32_t remote_channel, uint8_t msg)
{
    uint8_t buf[8];
    wb_t wb;
    wb_init(&wb, buf, sizeof(buf));
    wb_u8(&wb, msg);
    wb_u32(&wb, remote_channel);
    return ssh_send_packet(c, buf, wb.len);
}

static int send_channel_simple(ssh_conn_t *c, uint8_t msg)
{
    return send_channel_simple_to(c, c->remote_channel, msg);
}

static int send_channel_request(ssh_conn_t *c, const char *type, bool want_reply)
{
    uint8_t buf[96];
    wb_t wb;
    wb_init(&wb, buf, sizeof(buf));
    wb_u8(&wb, SSH_MSG_CHANNEL_REQUEST);
    wb_u32(&wb, c->remote_channel);
    wb_cstr(&wb, type);
    wb_u8(&wb, want_reply ? 1 : 0);
    return ssh_send_packet(c, buf, wb.len);
}

static int send_exit_status_to(ssh_conn_t *c, uint32_t remote_channel, uint32_t code)
{
    uint8_t buf[64];
    wb_t wb;
    wb_init(&wb, buf, sizeof(buf));
    wb_u8(&wb, SSH_MSG_CHANNEL_REQUEST);
    wb_u32(&wb, remote_channel);
    wb_cstr(&wb, "exit-status");
    wb_u8(&wb, 0);
    wb_u32(&wb, code);
    return ssh_send_packet(c, buf, wb.len);
}

static int send_exit_status(ssh_conn_t *c, uint32_t code)
{
    return send_exit_status_to(c, c->remote_channel, code);
}

static void ssh_finish_session(ssh_conn_t *c, uint32_t exit_code)
{
    if (c->channel_open) {
        send_exit_status(c, exit_code);
        send_channel_simple(c, SSH_MSG_CHANNEL_EOF);
        send_channel_simple(c, SSH_MSG_CHANNEL_CLOSE);
        c->channel_open = false;
    }
}

static int handle_global_request(ssh_conn_t *c, uint8_t *pl, size_t plen)
{
    rb_t rb;
    rb_init(&rb, pl + 1, plen - 1);
    char name[64] = "";
    rb_str_copy(&rb, name, sizeof(name));
    uint8_t want = rb_u8(&rb);
    if (rb.err) {
        return -1;
    }
    if (want) {
        uint8_t b = SSH_MSG_REQUEST_FAILURE;
        return ssh_send_packet(c, &b, 1);
    }
    return 0;
}

static void ssh_send_keepalive(ssh_conn_t *c)
{
    uint8_t buf[32];
    wb_t wb;
    wb_init(&wb, buf, sizeof(buf));
    wb_u8(&wb, SSH_MSG_IGNORE);
    wb_cstr(&wb, "ka");
    ssh_send_packet(c, buf, wb.len);
}

/* ------------------------------------------------------------------ */
/* SFTP subsystem (runs on the main channel of a dedicated SSH session) */
/* ------------------------------------------------------------------ */

typedef struct {
    ssh_conn_t *c;
} sftp_main_out_t;

static void sftp_main_send(void *user, const uint8_t *data, size_t len)
{
    sftp_main_out_t *o = (sftp_main_out_t *)user;
    ssh_channel_data(o->c, data, len);
}

typedef struct {
    ssh_conn_t *c;
    ssh_extra_chan_t *ec;
} sftp_extra_out_t;

static void sftp_extra_send(void *user, const uint8_t *data, size_t len)
{
    sftp_extra_out_t *o = (sftp_extra_out_t *)user;
    ssh_channel_send(o->c, o->ec->remote_channel, &o->ec->remote_window, o->ec->remote_maxpacket,
                     data, len);
}

static void extra_channel_puts(ssh_conn_t *c, ssh_extra_chan_t *ec, const char *s)
{
    ssh_channel_send(c, ec->remote_channel, &ec->remote_window, ec->remote_maxpacket,
                     (const uint8_t *)s, strlen(s));
}

static void extra_shell_write_raw(shell_ctx_t *ctx, const char *data, size_t len)
{
    ssh_extra_ctx_t *o = (ssh_extra_ctx_t *)ctx->user;
    if (o && o->c) {
        ssh_channel_send(o->c, o->remote_channel, &o->window, o->maxpacket, (const uint8_t *)data, len);
    }
}

static void extra_shell_write(shell_ctx_t *ctx, const char *data, size_t len)
{
    ssh_convert_crlf(ctx, data, len, extra_shell_write_raw);
}

static void extra_shell_prompt(ssh_conn_t *c, ssh_extra_chan_t *ec)
{
    char prompt[220];
    const char *user = c->username[0] ? c->username : "admin";
    const char *cwd = (ec->cwd[0] == '/') ? ec->cwd : "/";
    snprintf(prompt, sizeof(prompt), "%s@esp32s3:%s> ", user, cwd);
    extra_channel_puts(c, ec, prompt);
}

static void extra_shell_close(ssh_conn_t *c, ssh_extra_chan_t *ec, uint32_t code)
{
    send_exit_status_to(c, ec->remote_channel, code);
    send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_EOF);
    send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_CLOSE);
    if (ec->sftp) {
        sftp_session_destroy((sftp_session_t *)ec->sftp);
        ec->sftp = NULL;
    }
    ec->shell = false;
    ec->used = false;
}

static void extra_shell_start(ssh_conn_t *c, ssh_extra_chan_t *ec)
{
    ec->shell = true;
    ec->llen = 0;
    strlcpy(ec->cwd, "/", sizeof(ec->cwd));
    extra_channel_puts(c, ec, "\r\nESP32-S3 Platform Shell (esp32s3-platform v0.1.0)\r\nType 'help' for commands.\r\n\r\n");
    extra_shell_prompt(c, ec);
}

static void extra_shell_input(ssh_conn_t *c, ssh_extra_chan_t *ec, const uint8_t *data, size_t dlen)
{
    
    ssh_extra_ctx_t out = {
        .c = c,
        .remote_channel = ec->remote_channel,
        .window = ec->remote_window,
        .maxpacket = ec->remote_maxpacket,
    };
    shell_ctx_t sctx = {
        .write = extra_shell_write,
        .user = &out,
        .is_ssh = true,
        .username = c->username,
        .role = c->role,
    };
    strlcpy(sctx.cwd, ec->cwd, sizeof(sctx.cwd));
    for (size_t i = 0; i < dlen && ec->used; i++) {
        uint8_t ch = data[i];
        if (ec->pty) {
            if (ch == '\r' || ch == '\n') {
                extra_channel_puts(c, ec, "\r\n");
                ec->line[ec->llen] = 0;
                ec->llen = 0;
                if (strcmp(ec->line, "exit") == 0 || strcmp(ec->line, "logout") == 0) {
                    extra_shell_close(c, ec, 0);
                    break;
                }
                ESP_LOGI(TAG, "extra shell cmd ch=%u: %.160s", (unsigned)ec->local_channel, ec->line);
                int rc = shell_exec_line(&sctx, ec->line);
                (void)rc;
                out.window = ec->remote_window;
                strlcpy(ec->cwd, sctx.cwd, sizeof(ec->cwd));
                if (s_stop) {
                    extra_shell_close(c, ec, 0);
                    break;
                }
                extra_shell_prompt(c, ec);
            } else if (ch == 0x7f || ch == 0x08) {
                if (ec->llen > 0) {
                    ec->llen--;
                    extra_channel_puts(c, ec, "\b \b");
                }
            } else if (ch == 0x03) {
                ec->llen = 0;
                extra_channel_puts(c, ec, "^C\r\n");
                extra_shell_prompt(c, ec);
            } else if (ch >= 0x20 && ch < 0x7f) {
                if (ec->llen < sizeof(ec->line) - 1) {
                    ec->line[ec->llen++] = (char)ch;
                    char tmp[2] = {(char)ch, 0};
                    extra_channel_puts(c, ec, tmp);
                }
            }
        } else {
            if (ch == '\r' || ch == '\n') {
                ec->line[ec->llen] = 0;
                if (ec->llen > 0) {
                    ec->llen = 0;
                    if (strcmp(ec->line, "exit") == 0 || strcmp(ec->line, "logout") == 0) {
                        extra_shell_close(c, ec, 0);
                        break;
                    }
                    shell_exec_line(&sctx, ec->line);
                    out.window = ec->remote_window;
                    strlcpy(ec->cwd, sctx.cwd, sizeof(ec->cwd));
                }
            } else if (ch == 0x03) {
                ec->llen = 0;
            } else if (ch == 0x04 && ec->llen == 0) {
                extra_shell_close(c, ec, 0);
                break;
            } else if (ch >= 0x20 && ec->llen < sizeof(ec->line) - 1) {
                ec->line[ec->llen++] = (char)ch;
            }
        }
    }
    ec->remote_window = out.window;
}

static int sftp_loop(ssh_conn_t *c, sftp_session_t *sess)
{
    sftp_main_out_t out = {.c = c};
    int64_t last_tx_us = esp_timer_get_time();
    while (!s_stop && c->channel_open) {
        fd_set rfds;
        struct timeval tv = {0, 100000};
        FD_ZERO(&rfds);
        FD_SET(c->fd, &rfds);
        int r = select(c->fd + 1, &rfds, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) {
            if ((esp_timer_get_time() - last_tx_us) / 1000 >= 10000) {
                ssh_send_keepalive(c);
                last_tx_us = esp_timer_get_time();
            }
            continue;
        }
        uint8_t *pl;
        size_t plen;
        int rc = ssh_recv_packet(c, &pl, &plen, 3000);
        if (rc != 0) {
            ESP_LOGW(TAG, "sftp session receive ended rc=%d", rc);
            break;
        }
        last_tx_us = esp_timer_get_time();
        if (plen == 0) continue;
        uint8_t msg = pl[0];
        if (msg == SSH_MSG_CHANNEL_DATA) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            const uint8_t *data;
            size_t dlen;
            if (!rb_bytes(&rb, &data, &dlen) || rb.err) break;
            if (recip != 0) continue;
            sftp_session_input(sess, data, dlen, sftp_main_send, &out);
            uint8_t buf[16];
            wb_t wb;
            wb_init(&wb, buf, sizeof(buf));
            wb_u8(&wb, SSH_MSG_CHANNEL_WINDOW_ADJUST);
            wb_u32(&wb, c->remote_channel);
            wb_u32(&wb, (uint32_t)dlen);
            ssh_send_packet(c, buf, wb.len);
        } else if (msg == SSH_MSG_CHANNEL_WINDOW_ADJUST) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            uint32_t add = rb_u32(&rb);
            if (!rb.err && recip == 0) {
                c->remote_window += add;
            }
        } else if (msg == SSH_MSG_CHANNEL_EOF) {
            break;
        } else if (msg == SSH_MSG_CHANNEL_CLOSE) {
            send_channel_simple(c, SSH_MSG_CHANNEL_CLOSE);
            c->channel_open = false;
            break;
        } else if (msg == SSH_MSG_CHANNEL_REQUEST) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            rb_u32(&rb);
            char type[64] = "";
            rb_str_copy(&rb, type, sizeof(type));
            uint8_t want = rb_u8(&rb);
            if (want && !rb.err) {
                send_channel_simple(c, SSH_MSG_CHANNEL_SUCCESS);
            }
        } else if (msg == SSH_MSG_GLOBAL_REQUEST) {
            if (handle_global_request(c, pl, plen) != 0) break;
        } else if (msg == SSH_MSG_DISCONNECT) {
            break;
        }
    }
    return 0;
}

static void ssh_build_prompt(shell_ctx_t *sctx, char *prompt, size_t cap)
{
    const char *user = (sctx->username && sctx->username[0]) ? sctx->username : "admin";
    const char *cwd = (sctx->cwd[0] && sctx->cwd[0] == '/') ? sctx->cwd : "/";
    char sym = (sctx->role == SHELL_ROLE_ADMIN) ? '#' : '$';
    snprintf(prompt, cap, "%s@esp32s3:%s%c ", user, cwd, sym);
}

static void ssh_send_prompt(ssh_conn_t *c, shell_ctx_t *sctx)
{
    char prompt[220];
    ssh_build_prompt(sctx, prompt, sizeof(prompt));
    ssh_puts(c, prompt);
}

static void ssh_redraw_line(ssh_conn_t *c, shell_ctx_t *sctx, const char *line, int llen, int cursor)
{
    char prompt[220];
    ssh_build_prompt(sctx, prompt, sizeof(prompt));
    ssh_puts(c, "\r");
    ssh_puts(c, prompt);
    ssh_puts(c, line);
    ssh_puts(c, "\x1b[K");
    int back = llen - cursor;
    if (back > 0) {
        char seq[24];
        snprintf(seq, sizeof(seq), "\x1b[%dD", back);
        ssh_puts(c, seq);
    }
}

static void ssh_history_add(ssh_conn_t *c, const char *line)
{
    if (!line[0]) return;
    if (c->hist_count > 0 && strcmp(c->hist[c->hist_count - 1], line) == 0) return;
    if (c->hist_count < 16) {
        strlcpy(c->hist[c->hist_count++], line, sizeof(c->hist[0]));
    } else {
        memmove(c->hist[0], c->hist[1], sizeof(c->hist[0]) * 15);
        strlcpy(c->hist[15], line, sizeof(c->hist[0]));
    }
    FILE *f = fopen("/storage/.bash_history", "a");
    if (f) {
        fprintf(f, "%s\n", line);
        fclose(f);
    }
}

static void ssh_history_load(ssh_conn_t *c)
{
    c->hist_count = 0;
    c->hist_pos = 0;
    FILE *f = fopen("/storage/.bash_history", "r");
    if (!f) return;
    char line[192];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        if (!l) continue;
        if (c->hist_count < 16) strlcpy(c->hist[c->hist_count++], line, sizeof(c->hist[0]));
        else {
            memmove(c->hist[0], c->hist[1], sizeof(c->hist[0]) * 15);
            strlcpy(c->hist[15], line, sizeof(c->hist[0]));
        }
    }
    fclose(f);
    c->hist_pos = c->hist_count;
}

static int ssh_complete_token(ssh_conn_t *c, shell_ctx_t *sctx, char *line, int *llen, int cursor)
{
    int start = cursor;
    while (start > 0 && line[start - 1] != ' ' && line[start - 1] != '\t') start--;
    bool firsttok = true;
    for (int i = 0; i < start; i++) {
        if (line[i] != ' ' && line[i] != '\t') firsttok = false;
    }
    char prefix[192];
    int plen = cursor - start;
    if (plen > (int)sizeof(prefix) - 1) plen = (int)sizeof(prefix) - 1;
    memcpy(prefix, line + start, (size_t)plen);
    prefix[plen] = 0;
    char cand[24][256];
    int nc = 0;
    if (firsttok) {
        for (int i = 0; i < shell_count() && nc < 24; i++) {
            const shell_cmd_t *cmd = shell_get(i);
            if (cmd && strncmp(cmd->name, prefix, (size_t)plen) == 0) {
                snprintf(cand[nc], sizeof(cand[0]), "%s ", cmd->name);
                nc++;
            }
        }
    } else {
        const char *slash = strrchr(prefix, '/');
        char dirpart[192] = ".";
        char base[128];
        if (slash) {
            size_t dl = (size_t)(slash - prefix);
            if (dl >= sizeof(dirpart)) dl = sizeof(dirpart) - 1;
            memcpy(dirpart, prefix, dl);
            dirpart[dl] = 0;
            if (dl == 0) strcpy(dirpart, "/");
            strlcpy(base, slash + 1, sizeof(base));
        } else {
            strlcpy(base, prefix, sizeof(base));
        }
        size_t bl = strlen(base);
        static const char *v_etc[] = {"passwd", "group", "hostname", "hosts", "os-release", "issue", "motd", NULL};
        static const char *v_proc[] = {"stat", "meminfo", "cpuinfo", "loadavg", "uptime", "version", "mounts", "net", NULL};
        static const char *v_dev[] = {"null", "zero", "urandom", NULL};
        char resolved[SHELL_PATH_MAX];
        shell_resolve_path(sctx, dirpart, resolved, sizeof(resolved));
        static const char *v_root[] = {"apps", "storage", "etc", "home", "proc", "dev", "tmp", NULL};
        const char **virt = NULL;
        if (strcmp(resolved, "/etc") == 0) virt = v_etc;
        else if (strcmp(resolved, "/proc") == 0) virt = v_proc;
        else if (strcmp(resolved, "/dev") == 0) virt = v_dev;
        else if (strcmp(resolved, "/") == 0) virt = v_root;
        if (virt) {
            for (int i = 0; virt[i] && nc < 24; i++) {
                if (strncmp(virt[i], base, bl) == 0) {
                    const char *suffix = (virt == v_root) ? "/" : "";
                    if (slash) snprintf(cand[nc], sizeof(cand[0]), "%.100s%s%.120s%s", dirpart,
                                        dirpart[strlen(dirpart) - 1] == '/' ? "" : "/", virt[i], suffix);
                    else snprintf(cand[nc], sizeof(cand[0]), "%.120s%s", virt[i], suffix);
                    nc++;
                }
            }
        } else {
            DIR *d = opendir(resolved);
            if (d) {
                struct dirent *e;
                while ((e = readdir(d)) != NULL && nc < 24) {
                    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                    if (e->d_name[0] == '.' && base[0] != '.') continue;
                    if (strncmp(e->d_name, base, bl) != 0) continue;
                    char full[512];
                    snprintf(full, sizeof(full), "%s%s%s", resolved, strcmp(resolved, "/") == 0 ? "" : "/", e->d_name);
                    struct stat st;
                    bool isdir = (stat(full, &st) == 0 && S_ISDIR(st.st_mode));
                    if (slash) snprintf(cand[nc], sizeof(cand[0]), "%.100s%s%.120s%s", dirpart,
                                        dirpart[strlen(dirpart) - 1] == '/' ? "" : "/", e->d_name, isdir ? "/" : " ");
                    else snprintf(cand[nc], sizeof(cand[0]), "%.120s%s", e->d_name, isdir ? "/" : " ");
                    nc++;
                }
                closedir(d);
            }
        }
    }
    if (nc == 0) return 0;
    if (nc == 1) {
        int add = (int)strlen(cand[0]);
        if (*llen - plen + add >= 255) return 0;
        memmove(line + start + add, line + cursor, (size_t)(*llen - cursor));
        memcpy(line + start, cand[0], (size_t)add);
        *llen = *llen - plen + add;
        line[*llen] = 0;
        return start + add;
    }
    /* print candidate list */
    ssh_puts(c, "\r\n");
    int col = 0;
    for (int i = 0; i < nc; i++) {
        int l = (int)strlen(cand[i]);
        if (col + l > 70) {
            ssh_puts(c, "\r\n");
            col = 0;
        }
        ssh_puts(c, cand[i]);
        if (col + l + 1 < 70) ssh_puts(c, "  ");
        col += l + 2;
    }
    ssh_puts(c, "\r\n");
    return -1; /* redraw without changing line */
}

static int ssh_shell_interactive(ssh_conn_t *c, shell_ctx_t *sctx)
{
    char line[256];
    memset(line, 0, sizeof(line));
    size_t llen = 0;
    c->cursor = 0;
    c->esc_state = 0;
    c->esc_len = 0;
    c->pty ? (void)0 : (void)0;
    sctx->is_tty = true;
    ssh_history_load(c);
    c->shell_active = true;
    ssh_puts(c, "\r\nESP32-S3 Platform Shell (esp32s3-platform v0.1.0)\r\nType 'help' for commands.\r\n\r\n");
    ssh_send_prompt(c, sctx);
    int64_t last_rx_us = esp_timer_get_time();

    while (!s_stop && c->channel_open) {
        fd_set rfds;
        struct timeval tv = {0, 100000};
        FD_ZERO(&rfds);
        FD_SET(c->fd, &rfds);
        int r = select(c->fd + 1, &rfds, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            ESP_LOGW(TAG, "select failed errno=%d", errno);
            break;
        }
        if (r == 0) {
            /* keep NAT / WiFi / router idle timers alive while the terminal is idle */
            if ((esp_timer_get_time() - last_rx_us) / 1000 >= 10000) {
                ssh_send_keepalive(c);
                last_rx_us = esp_timer_get_time();
            }
            continue;
        }
        uint8_t *pl;
        size_t plen;
        int rc = ssh_recv_packet(c, &pl, &plen, 3000);
        if (rc != 0) {
            ESP_LOGW(TAG, "shell session receive ended rc=%d", rc);
            break;
        }
        last_rx_us = esp_timer_get_time();
        if (plen == 0) {
            continue;
        }
        uint8_t msg = pl[0];
        if (msg == SSH_MSG_CHANNEL_DATA) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            const uint8_t *data;
            size_t dlen;
            if (!rb_bytes(&rb, &data, &dlen) || rb.err) {
                break;
            }
            ssh_extra_chan_t *dst = NULL;
            if (recip != 0) {
                for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                    if (c->extra[i].used && c->extra[i].local_channel == recip) {
                        dst = &c->extra[i];
                        break;
                    }
                }
            }
            /* replenish our window credit on the channel the data came from */
            {
                uint8_t buf[16];
                wb_t wb;
                wb_init(&wb, buf, sizeof(buf));
                wb_u8(&wb, SSH_MSG_CHANNEL_WINDOW_ADJUST);
                wb_u32(&wb, dst ? dst->remote_channel : c->remote_channel);
                wb_u32(&wb, (uint32_t)dlen);
                ssh_send_packet(c, buf, wb.len);
            }
            if (recip != 0) {
                if (dst && dst->sftp) {
                    sftp_extra_out_t out = {.c = c, .ec = dst};
                    sftp_session_input((sftp_session_t *)dst->sftp, data, dlen, sftp_extra_send, &out);
                } else if (dst && dst->shell) {
                    extra_shell_input(c, dst, data, dlen);
                } else {
                    ESP_LOGI(TAG, "shell extra data ch=%u len=%u: %.60s", (unsigned)recip,
                             (unsigned)dlen, (const char *)data);
                }
                continue;
            }
            for (size_t i = 0; i < dlen && !c->exit_requested; i++) {
                uint8_t ch = data[i];
                if (c->pty) {
                    if (c->esc_state == 1) {
                        if (ch == '[' || ch == 'O') {
                            c->esc_state = 2;
                            c->esc_len = 0;
                        } else {
                            c->esc_state = 0;
                        }
                        continue;
                    }
                    if (c->esc_state == 2) {
                        if (c->esc_len < (int)sizeof(c->esc_buf) - 1) c->esc_buf[c->esc_len++] = (char)ch;
                        if (ch >= 0x40 && ch <= 0x7e) {
                            c->esc_buf[c->esc_len] = 0;
                            c->esc_state = 0;
                            if (ch == 'A') {
                                if (c->hist_pos > 0) {
                                    if (c->hist_pos == c->hist_count) strlcpy(c->hist_save, line, sizeof(c->hist_save));
                                    c->hist_pos--;
                                    strlcpy(line, c->hist[c->hist_pos], sizeof(line));
                                    llen = strlen(line);
                                    c->cursor = (int)llen;
                                    ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                                }
                            } else if (ch == 'B') {
                                if (c->hist_pos < c->hist_count) {
                                    c->hist_pos++;
                                    if (c->hist_pos == c->hist_count) strlcpy(line, c->hist_save, sizeof(line));
                                    else strlcpy(line, c->hist[c->hist_pos], sizeof(line));
                                    llen = strlen(line);
                                    c->cursor = (int)llen;
                                    ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                                }
                            } else if (ch == 'C') {
                                if (c->cursor < (int)llen) c->cursor++;
                                ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                            } else if (ch == 'D') {
                                if (c->cursor > 0) c->cursor--;
                                ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                            } else if (ch == 'H') {
                                c->cursor = 0;
                                ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                            } else if (ch == 'F') {
                                c->cursor = (int)llen;
                                ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                            } else if (ch == '~' && c->esc_len >= 2 && c->esc_buf[0] == '3') {
                                if (c->cursor < (int)llen) {
                                    memmove(line + c->cursor, line + c->cursor + 1, llen - (size_t)c->cursor);
                                    llen--;
                                    ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                                }
                            }
                        }
                        continue;
                    }
                    if (ch == 0x1b) {
                        c->esc_state = 1;
                        continue;
                    }
                    if (ch == '\r' || ch == '\n') {
                        ssh_puts(c, "\r\n");
                        line[llen] = 0;
                        ssh_history_add(c, line);
                        llen = 0;
                        c->cursor = 0;
                        c->hist_pos = c->hist_count;
                        if (strcmp(line, "exit") == 0 || strcmp(line, "logout") == 0) {
                            c->exit_requested = true;
                            break;
                        }
                        shell_exec_line(sctx, line);
                        if (s_stop) {
                            break;
                        }
                        ssh_send_prompt(c, sctx);
                    } else if (ch == 0x7f || ch == 0x08) {
                        if (c->cursor > 0) {
                            memmove(line + c->cursor - 1, line + c->cursor, llen - (size_t)c->cursor);
                            llen--;
                            c->cursor--;
                            ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                        }
                    } else if (ch == 0x03) {
                        llen = 0;
                        c->cursor = 0;
                        c->hist_pos = c->hist_count;
                        ssh_puts(c, "^C\r\n");
                        ssh_send_prompt(c, sctx);
                    } else if (ch == 0x04) {
                        if (llen == 0) {
                            c->exit_requested = true;
                        }
                    } else if (ch == 0x01) {
                        c->cursor = 0;
                        ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                    } else if (ch == 0x05) {
                        c->cursor = (int)llen;
                        ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                    } else if (ch == 0x0b) {
                        llen = (size_t)c->cursor;
                        ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                    } else if (ch == 0x15) {
                        memmove(line, line + c->cursor, llen - (size_t)c->cursor);
                        llen -= (size_t)c->cursor;
                        c->cursor = 0;
                        ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                    } else if (ch == 0x17) {
                        int p = c->cursor;
                        while (p > 0 && line[p - 1] == ' ') p--;
                        while (p > 0 && line[p - 1] != ' ') p--;
                        memmove(line + p, line + c->cursor, llen - (size_t)c->cursor);
                        llen -= (size_t)(c->cursor - p);
                        c->cursor = p;
                        ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                    } else if (ch == 0x0c) {
                        ssh_puts(c, "\x1b[2J\x1b[H");
                        ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                    } else if (ch == 0x09) {
                        int len_i = (int)llen;
                        int newcur = ssh_complete_token(c, sctx, line, &len_i, c->cursor);
                        llen = (size_t)len_i;
                        if (newcur >= 0) c->cursor = newcur;
                        ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                    } else if (ch >= 0x20 && ch < 0x7f) {
                        if (llen < sizeof(line) - 1) {
                            if (c->cursor == (int)llen) {
                                line[llen++] = (char)ch;
                                c->cursor++;
                                char tmp[2] = {(char)ch, 0};
                                ssh_puts(c, tmp);
                            } else {
                                memmove(line + c->cursor + 1, line + c->cursor, llen - (size_t)c->cursor);
                                line[c->cursor] = (char)ch;
                                llen++;
                                c->cursor++;
                                ssh_redraw_line(c, sctx, line, (int)llen, c->cursor);
                            }
                            line[llen] = 0;
                        }
                    }
                } else {
                    if (ch == '\r' || ch == '\n') {
                        line[llen] = 0;
                        if (llen > 0) {
                            llen = 0;
                            if (strcmp(line, "exit") == 0 || strcmp(line, "logout") == 0) {
                                c->exit_requested = true;
                                break;
                            }
                            shell_exec_line(sctx, line);
                            if (s_stop) {
                                break;
                            }
                        }
                    } else if (ch == 0x03) {
                        llen = 0;
                    } else if (ch == 0x04 && llen == 0) {
                        c->exit_requested = true;
                    } else if (ch >= 0x20 && llen < sizeof(line) - 1) {
                        line[llen++] = (char)ch;
                    }
                }
            }
            if (c->exit_requested) {
                break;
            }
        } else if (msg == SSH_MSG_CHANNEL_OPEN) {
            /* support extra session channels while the shell is active (FinalShell monitor etc.) */
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            char type[64] = "";
            rb_str_copy(&rb, type, sizeof(type));
            uint32_t sender = rb_u32(&rb);
            uint32_t init_win = rb_u32(&rb);
            uint32_t maxpkt = rb_u32(&rb);
            if (rb.err) {
                break;
            }
            int slot = -1;
            bool is_session = (strcmp(type, "session") == 0);
            if (is_session) {
                for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                    if (!c->extra[i].used) {
                        slot = i;
                        break;
                    }
                }
            }
            if (is_session && slot >= 0) {
                ssh_extra_chan_t *ec = &c->extra[slot];
                memset(ec, 0, sizeof(*ec));
                ec->used = true;
                ec->local_channel = (uint32_t)(slot + 1);
                ec->remote_channel = sender;
                ec->remote_window = init_win;
                ec->remote_maxpacket = maxpkt ? maxpkt : 4096;
                if (ec->remote_maxpacket > 16384) {
                    ec->remote_maxpacket = 16384;
                }
                uint8_t obuf[64];
                wb_t owb;
                wb_init(&owb, obuf, sizeof(obuf));
                wb_u8(&owb, SSH_MSG_CHANNEL_OPEN_CONFIRMATION);
                wb_u32(&owb, sender);
                wb_u32(&owb, ec->local_channel);
                wb_u32(&owb, 0x40000);
                wb_u32(&owb, 4096);
                if (owb.err || ssh_send_packet(c, obuf, owb.len) != 0) {
                    break;
                }
            } else {
                uint8_t obuf[160];
                wb_t owb;
                wb_init(&owb, obuf, sizeof(obuf));
                wb_u8(&owb, SSH_MSG_CHANNEL_OPEN_FAILURE);
                wb_u32(&owb, sender);
                wb_u32(&owb, is_session ? 4 : 3);
                wb_cstr(&owb, is_session ? "too many channels" : "unsupported channel type");
                wb_cstr(&owb, "");
                ssh_send_packet(c, obuf, owb.len);
            }
        } else if (msg == SSH_MSG_CHANNEL_WINDOW_ADJUST) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            uint32_t add = rb_u32(&rb);
            if (!rb.err) {
                if (recip == 0) {
                    c->remote_window += add;
                } else {
                    for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                        if (c->extra[i].used && c->extra[i].local_channel == recip) {
                            c->extra[i].remote_window += add;
                        }
                    }
                }
            }
        } else if (msg == SSH_MSG_CHANNEL_EOF) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            if (!rb.err && recip == 0) {
                c->exit_requested = true;
            }
        } else if (msg == SSH_MSG_CHANNEL_CLOSE) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            if (!rb.err && recip != 0) {
                for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                    if (c->extra[i].used && c->extra[i].local_channel == recip) {
                        ESP_LOGI(TAG, "CLOSE extra ch=%u", (unsigned)recip);
                        send_channel_simple_to(c, c->extra[i].remote_channel, SSH_MSG_CHANNEL_CLOSE);
                        if (c->extra[i].sftp) {
                            sftp_session_destroy((sftp_session_t *)c->extra[i].sftp);
                            c->extra[i].sftp = NULL;
                        }
                        c->extra[i].used = false;
                    }
                }
            } else {
                send_channel_simple(c, SSH_MSG_CHANNEL_CLOSE);
                c->channel_open = false;
                c->shell_active = false;
                return 0;
            }
        } else if (msg == SSH_MSG_CHANNEL_REQUEST) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            char type[64] = "";
            rb_str_copy(&rb, type, sizeof(type));
            uint8_t want = rb_u8(&rb);
            if (rb.err) {
                break;
            }
            if (recip == 0) {
                if (want) {
                    send_channel_simple_to(c, c->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                }
            } else {
                ssh_extra_chan_t *ec = NULL;
                for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                    if (c->extra[i].used && c->extra[i].local_channel == recip) {
                        ec = &c->extra[i];
                        break;
                    }
                }
                if (!ec) {
                    if (want) {
                        send_channel_simple_to(c, c->remote_channel, SSH_MSG_CHANNEL_FAILURE);
                    }
                } else if (strcmp(type, "subsystem") == 0) {
                    const uint8_t *name;
                    size_t nlen;
                    if (!rb_bytes(&rb, &name, &nlen) || rb.err) {
                        break;
                    }
                    char sub[32];
                    size_t sl = nlen < sizeof(sub) - 1 ? nlen : sizeof(sub) - 1;
                    memcpy(sub, name, sl);
                    sub[sl] = 0;
                    if (strcmp(sub, "sftp") == 0) {
                        if (want) {
                            send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                        }
                        if (ec->sftp) {
                            sftp_session_destroy((sftp_session_t *)ec->sftp);
                        }
                        ec->sftp = sftp_session_create();
                        ESP_LOGI(TAG, "SFTP subsystem started on extra channel");
                    } else if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_FAILURE);
                    }
                } else if (strcmp(type, "exec") == 0) {
                    const uint8_t *cmd;
                    size_t cmdlen;
                    if (!rb_bytes(&rb, &cmd, &cmdlen) || rb.err) {
                        ec->used = false;
                        break;
                    }
                    char cmdbuf[1024];
                    size_t cl = cmdlen < sizeof(cmdbuf) - 1 ? cmdlen : sizeof(cmdbuf) - 1;
                    memcpy(cmdbuf, cmd, cl);
                    cmdbuf[cl] = 0;
                    if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                    }
                    ssh_extra_ctx_t out = {
                        .c = c,
                        .remote_channel = ec->remote_channel,
                        .window = ec->remote_window,
                        .maxpacket = ec->remote_maxpacket,
                    };
                    shell_ctx_t ectx = {
                        .write = ssh_extra_write_raw,
                        .user = &out,
                        .is_ssh = true,
                        .username = c->username,
                        .role = c->role,
                    };
                    strlcpy(ectx.cwd, "/", sizeof(ectx.cwd));
                    int rc = shell_exec_line(&ectx, cmdbuf);
                    uint32_t code = rc < 0 ? (uint32_t)(-rc) : (uint32_t)rc;
                    send_exit_status_to(c, ec->remote_channel, code);
                    send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_EOF);
                    send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_CLOSE);
                    ec->used = false;
                } else if (strcmp(type, "shell") == 0) {
                    if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                    }
                    ESP_LOGI(TAG, "extra shell requested on ch=%u", (unsigned)ec->local_channel);
                    extra_shell_start(c, ec);
                } else if (strcmp(type, "pty-req") == 0) {
                    ec->pty = true;
                    if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                    }
                } else if (strcmp(type, "env") == 0 || strcmp(type, "window-change") == 0 ||
                           strcmp(type, "signal") == 0) {
                    if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                    }
                } else {
                    if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_FAILURE);
                    }
                }
            }
        } else if (msg == SSH_MSG_GLOBAL_REQUEST) {
            if (handle_global_request(c, pl, plen) != 0) {
                break;
            }
        } else if (msg == SSH_MSG_DISCONNECT) {
            return 0;
        }
    }
    for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
        if (c->extra[i].sftp) {
            sftp_session_destroy((sftp_session_t *)c->extra[i].sftp);
            c->extra[i].sftp = NULL;
        }
    }
    ssh_finish_session(c, 0);
    c->shell_active = false;
    return 0;
}

/* returns true if the connection should be closed after this */
static int ssh_connection_loop(ssh_conn_t *c)
{
    shell_ctx_t sctx = {
        .write = ssh_ctx_write_raw,
        .user = c,
        .is_ssh = true,
        .username = c->username,
        .role = c->role,
        .cwd = "/",
    };
    uint32_t exit_code = 0;
    while (!s_stop) {
        uint8_t *pl;
        size_t plen;
        int ret = ssh_recv_packet(c, &pl, &plen, 30000);
        if (ret != 0) {
            break;
        }
        if (plen == 0) {
            continue;
        }
        uint8_t msg = pl[0];
        if (msg == SSH_MSG_CHANNEL_OPEN) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            char type[64] = "";
            rb_str_copy(&rb, type, sizeof(type));
            uint32_t sender = rb_u32(&rb);
            uint32_t init_win = rb_u32(&rb);
            uint32_t maxpkt = rb_u32(&rb);
            if (rb.err) {
                break;
            }
            if (strcmp(type, "session") == 0 && !c->channel_open) {
                c->remote_channel = sender;
                c->remote_window = init_win;
                c->remote_maxpacket = maxpkt ? maxpkt : 4096;
                if (c->remote_maxpacket > 16384) {
                    c->remote_maxpacket = 16384;
                }
                c->channel_open = true;
                uint8_t buf[64];
                wb_t wb;
                wb_init(&wb, buf, sizeof(buf));
                wb_u8(&wb, SSH_MSG_CHANNEL_OPEN_CONFIRMATION);
                wb_u32(&wb, sender);
                wb_u32(&wb, 0);        /* our channel id */
                wb_u32(&wb, 0x40000);  /* our initial window */
                wb_u32(&wb, 4096);     /* our max packet */
                if (ssh_send_packet(c, buf, wb.len) != 0) {
                    break;
                }
            } else if (strcmp(type, "session") == 0) {
                /* extra session channel opened before shell (FinalShell SFTP etc.) */
                int slot = -1;
                for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                    if (!c->extra[i].used) {
                        slot = i;
                        break;
                    }
                }
                if (slot >= 0) {
                    ssh_extra_chan_t *ec = &c->extra[slot];
                    memset(ec, 0, sizeof(*ec));
                    ec->used = true;
                    ec->local_channel = (uint32_t)(slot + 1);
                    ec->remote_channel = sender;
                    ec->remote_window = init_win;
                    ec->remote_maxpacket = maxpkt ? maxpkt : 4096;
                    if (ec->remote_maxpacket > 16384) {
                        ec->remote_maxpacket = 16384;
                    }
                    uint8_t obuf[64];
                    wb_t owb;
                    wb_init(&owb, obuf, sizeof(obuf));
                    wb_u8(&owb, SSH_MSG_CHANNEL_OPEN_CONFIRMATION);
                    wb_u32(&owb, sender);
                    wb_u32(&owb, ec->local_channel);
                    wb_u32(&owb, 0x40000);
                    wb_u32(&owb, 4096);
                    if (owb.err || ssh_send_packet(c, obuf, owb.len) != 0) {
                        break;
                    }
                } else {
                    uint8_t buf[160];
                    wb_t wb;
                    wb_init(&wb, buf, sizeof(buf));
                    wb_u8(&wb, SSH_MSG_CHANNEL_OPEN_FAILURE);
                    wb_u32(&wb, sender);
                    wb_u32(&wb, 4);
                    wb_cstr(&wb, "too many channels");
                    wb_cstr(&wb, "");
                    ssh_send_packet(c, buf, wb.len);
                }
            } else {
                uint8_t buf[160];
                wb_t wb;
                wb_init(&wb, buf, sizeof(buf));
                wb_u8(&wb, SSH_MSG_CHANNEL_OPEN_FAILURE);
                wb_u32(&wb, sender);
                wb_u32(&wb, 3); /* unknown channel type */
                wb_cstr(&wb, "unsupported channel type");
                wb_cstr(&wb, "");
                ssh_send_packet(c, buf, wb.len);
            }
        } else if (msg == SSH_MSG_CHANNEL_REQUEST) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            char type[64] = "";
            rb_str_copy(&rb, type, sizeof(type));
            uint8_t want = rb_u8(&rb);
            if (rb.err) {
                break;
            }
            if (recip != 0) {
                ssh_extra_chan_t *ec = NULL;
                for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                    if (c->extra[i].used && c->extra[i].local_channel == recip) {
                        ec = &c->extra[i];
                        break;
                    }
                }
                if (!ec) {
                    if (want) {
                        uint8_t buf[8];
                        wb_t wb;
                        wb_init(&wb, buf, sizeof(buf));
                        wb_u8(&wb, SSH_MSG_CHANNEL_FAILURE);
                        wb_u32(&wb, c->remote_channel);
                        ssh_send_packet(c, buf, wb.len);
                    }
                    continue;
                }
                if (strcmp(type, "subsystem") == 0) {
                    const uint8_t *name;
                    size_t nlen;
                    if (!rb_bytes(&rb, &name, &nlen) || rb.err) {
                        break;
                    }
                    char sub[32];
                    size_t sl = nlen < sizeof(sub) - 1 ? nlen : sizeof(sub) - 1;
                    memcpy(sub, name, sl);
                    sub[sl] = 0;
                    if (strcmp(sub, "sftp") == 0) {
                        if (want) {
                            send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                        }
                        if (ec->sftp) {
                            sftp_session_destroy((sftp_session_t *)ec->sftp);
                        }
                        ec->sftp = sftp_session_create();
                        ESP_LOGI(TAG, "SFTP subsystem started on extra channel %u (pre-shell)",
                                 (unsigned)ec->local_channel);
                    } else if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_FAILURE);
                    }
                } else if (strcmp(type, "exec") == 0) {
                    const uint8_t *cmd;
                    size_t cmdlen;
                    if (!rb_bytes(&rb, &cmd, &cmdlen) || rb.err) {
                        break;
                    }
                    char cmdbuf[1024];
                    size_t cl = cmdlen < sizeof(cmdbuf) - 1 ? cmdlen : sizeof(cmdbuf) - 1;
                    memcpy(cmdbuf, cmd, cl);
                    cmdbuf[cl] = 0;
                    if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                    }
                    ssh_extra_ctx_t out = {
                        .c = c,
                        .remote_channel = ec->remote_channel,
                        .window = ec->remote_window,
                        .maxpacket = ec->remote_maxpacket,
                    };
                    shell_ctx_t ectx = {
                        .write = ssh_extra_write_raw,
                        .user = &out,
                        .is_ssh = true,
                        .username = c->username,
                        .role = c->role,
                    };
                    strlcpy(ectx.cwd, "/", sizeof(ectx.cwd));
                    int rc = shell_exec_line(&ectx, cmdbuf);
                    uint32_t code = rc < 0 ? (uint32_t)(-rc) : (uint32_t)rc;
                    send_exit_status_to(c, ec->remote_channel, code);
                    send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_EOF);
                    send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_CLOSE);
                    ec->used = false;
                } else if (strcmp(type, "shell") == 0) {
                    if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                    }
                    ESP_LOGI(TAG, "extra shell requested on ch=%u (pre-shell)", (unsigned)ec->local_channel);
                    extra_shell_start(c, ec);
                } else if (strcmp(type, "pty-req") == 0) {
                    ec->pty = true;
                    if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                    }
                } else if (strcmp(type, "env") == 0 || strcmp(type, "window-change") == 0 ||
                           strcmp(type, "signal") == 0) {
                    if (want) {
                        send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_SUCCESS);
                    }
                } else if (want) {
                    send_channel_simple_to(c, ec->remote_channel, SSH_MSG_CHANNEL_FAILURE);
                }
                continue;
            }
            if (strcmp(type, "pty-req") == 0) {
                c->pty = true;
                if (want) {
                    uint8_t buf[8];
                    wb_t wb;
                    wb_init(&wb, buf, sizeof(buf));
                    wb_u8(&wb, SSH_MSG_CHANNEL_SUCCESS);
                    wb_u32(&wb, c->remote_channel);
                    ssh_send_packet(c, buf, wb.len);
                }
            } else if (strcmp(type, "shell") == 0) {
                if (want) {
                    uint8_t buf[8];
                    wb_t wb;
                    wb_init(&wb, buf, sizeof(buf));
                    wb_u8(&wb, SSH_MSG_CHANNEL_SUCCESS);
                    wb_u32(&wb, c->remote_channel);
                    if (ssh_send_packet(c, buf, wb.len) != 0) {
                        break;
                    }
                }
                sctx.write = ssh_ctx_write; /* interactive pty needs CRLF for every '\n' */
                ssh_shell_interactive(c, &sctx);
                return 0;
            } else if (strcmp(type, "exec") == 0) {
                const uint8_t *cmd;
                size_t cmdlen;
                if (!rb_bytes(&rb, &cmd, &cmdlen) || rb.err) {
                    break;
                }
                char cmdbuf[1024];
                size_t cl = cmdlen < sizeof(cmdbuf) - 1 ? cmdlen : sizeof(cmdbuf) - 1;
                memcpy(cmdbuf, cmd, cl);
                cmdbuf[cl] = 0;
                if (want) {
                    uint8_t buf[8];
                    wb_t wb;
                    wb_init(&wb, buf, sizeof(buf));
                    wb_u8(&wb, SSH_MSG_CHANNEL_SUCCESS);
                    wb_u32(&wb, c->remote_channel);
                    if (ssh_send_packet(c, buf, wb.len) != 0) {
                        break;
                    }
                }
                int rc = shell_exec_line(&sctx, cmdbuf);
                exit_code = rc < 0 ? (uint32_t)(-rc) : (uint32_t)rc;
                ssh_finish_session(c, exit_code);
                return 0;
            } else if (strcmp(type, "subsystem") == 0) {
                const uint8_t *name;
                size_t nlen;
                if (!rb_bytes(&rb, &name, &nlen) || rb.err) {
                    break;
                }
                char sub[32];
                size_t sl = nlen < sizeof(sub) - 1 ? nlen : sizeof(sub) - 1;
                memcpy(sub, name, sl);
                sub[sl] = 0;
                if (strcmp(sub, "sftp") == 0) {
                    if (want) {
                        uint8_t buf[8];
                        wb_t wb;
                        wb_init(&wb, buf, sizeof(buf));
                        wb_u8(&wb, SSH_MSG_CHANNEL_SUCCESS);
                        wb_u32(&wb, c->remote_channel);
                        if (ssh_send_packet(c, buf, wb.len) != 0) {
                            break;
                        }
                    }
                    sftp_session_t *sess = sftp_session_create();
                    if (!sess) {
                        break;
                    }
                    ESP_LOGI(TAG, "SFTP subsystem started");
                    c->shell_active = true;
                    sftp_loop(c, sess);
                    sftp_session_destroy(sess);
                    c->shell_active = false;
                    return 0;
                } else if (want) {
                    uint8_t buf[8];
                    wb_t wb;
                    wb_init(&wb, buf, sizeof(buf));
                    wb_u8(&wb, SSH_MSG_CHANNEL_FAILURE);
                    wb_u32(&wb, c->remote_channel);
                    ssh_send_packet(c, buf, wb.len);
                }
            } else if (strcmp(type, "window-change") == 0) {
                if (want) {
                    uint8_t buf[8];
                    wb_t wb;
                    wb_init(&wb, buf, sizeof(buf));
                    wb_u8(&wb, SSH_MSG_CHANNEL_SUCCESS);
                    wb_u32(&wb, c->remote_channel);
                    ssh_send_packet(c, buf, wb.len);
                }
            } else if (strcmp(type, "env") == 0) {
                if (want) {
                    uint8_t buf[8];
                    wb_t wb;
                    wb_init(&wb, buf, sizeof(buf));
                    wb_u8(&wb, SSH_MSG_CHANNEL_SUCCESS);
                    wb_u32(&wb, c->remote_channel);
                    ssh_send_packet(c, buf, wb.len);
                }
            } else {
                if (want) {
                    uint8_t buf[8];
                    wb_t wb;
                    wb_init(&wb, buf, sizeof(buf));
                    wb_u8(&wb, SSH_MSG_CHANNEL_FAILURE);
                    wb_u32(&wb, c->remote_channel);
                    ssh_send_packet(c, buf, wb.len);
                }
            }
        } else if (msg == SSH_MSG_CHANNEL_WINDOW_ADJUST) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            uint32_t add = rb_u32(&rb);
            if (!rb.err) {
                if (recip == 0) {
                    c->remote_window += add;
                } else {
                    for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                        if (c->extra[i].used && c->extra[i].local_channel == recip) {
                            c->extra[i].remote_window += add;
                        }
                    }
                }
            }
        } else if (msg == SSH_MSG_CHANNEL_CLOSE) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            if (!rb.err && recip != 0) {
                for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                    if (c->extra[i].used && c->extra[i].local_channel == recip) {
                        ESP_LOGI(TAG, "CLOSE extra ch=%u", (unsigned)recip);
                        send_channel_simple_to(c, c->extra[i].remote_channel, SSH_MSG_CHANNEL_CLOSE);
                        if (c->extra[i].sftp) {
                            sftp_session_destroy((sftp_session_t *)c->extra[i].sftp);
                            c->extra[i].sftp = NULL;
                        }
                        c->extra[i].used = false;
                    }
                }
            } else {
                send_channel_simple(c, SSH_MSG_CHANNEL_CLOSE);
                break;
            }
        } else if (msg == SSH_MSG_GLOBAL_REQUEST) {
            if (handle_global_request(c, pl, plen) != 0) {
                break;
            }
        } else if (msg == SSH_MSG_DISCONNECT) {
            break;
        } else if (msg == SSH_MSG_CHANNEL_DATA) {
            rb_t rb;
            rb_init(&rb, pl + 1, plen - 1);
            uint32_t recip = rb_u32(&rb);
            const uint8_t *data;
            size_t dlen;
            if (!rb_bytes(&rb, &data, &dlen) || rb.err) {
                break;
            }
            ssh_extra_chan_t *dst = NULL;
            if (recip != 0) {
                for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
                    if (c->extra[i].used && c->extra[i].local_channel == recip) {
                        dst = &c->extra[i];
                        break;
                    }
                }
            }
            if (dst) {
                uint8_t buf[16];
                wb_t wb;
                wb_init(&wb, buf, sizeof(buf));
                wb_u8(&wb, SSH_MSG_CHANNEL_WINDOW_ADJUST);
                wb_u32(&wb, dst->remote_channel);
                wb_u32(&wb, (uint32_t)dlen);
                ssh_send_packet(c, buf, wb.len);
                if (dst->sftp) {
                    sftp_extra_out_t out = {.c = c, .ec = dst};
                    sftp_session_input((sftp_session_t *)dst->sftp, data, dlen, sftp_extra_send, &out);
                } else if (dst->shell) {
                    extra_shell_input(c, dst, data, dlen);
                } else {
                    ESP_LOGI(TAG, "conn extra data ch=%u len=%u: %.60s", (unsigned)recip,
                             (unsigned)dlen, (const char *)data);
                }
            }
        }
    }
    for (int i = 0; i < SSH_MAX_EXTRA_CHANNELS; i++) {
        if (c->extra[i].sftp) {
            sftp_session_destroy((sftp_session_t *)c->extra[i].sftp);
            c->extra[i].sftp = NULL;
        }
        c->extra[i].used = false;
    }
    ssh_finish_session(c, exit_code);
    return 0;
}

static int client_count(void)
{
    int n = 0;
    portENTER_CRITICAL(&s_clients_mux);
    for (int i = 0; i < SSH_MAX_CLIENTS; i++) {
        if (s_clients[i].used) n++;
    }
    portEXIT_CRITICAL(&s_clients_mux);
    return n;
}

static void ssh_client_task(void *arg)
{
    int fd = (int)(intptr_t)arg;
    ssh_conn_t *c = calloc(1, sizeof(ssh_conn_t));
    if (!c) {
        ESP_LOGE(TAG, "out of memory for ssh connection");
        goto done;
    }
    c->fd = fd;
    ESP_LOGI(TAG, "client connected");
    if (s_kex_lock) {
        xSemaphoreTake(s_kex_lock, portMAX_DELAY);
    }
    int hs = ssh_do_handshake(c);
    if (s_kex_lock) {
        xSemaphoreGive(s_kex_lock);
    }
    if (hs == 0) {
        if (ssh_do_auth(c) == 0) {
            ssh_connection_loop(c);
        }
    }
    cipher_reset(&c->tx);
    cipher_reset(&c->rx);
    free(c);
    ESP_LOGI(TAG, "client disconnected");
done:
    shutdown(fd, SHUT_RDWR);
    close(fd);
    portENTER_CRITICAL(&s_clients_mux);
    for (int i = 0; i < SSH_MAX_CLIENTS; i++) {
        if (s_clients[i].used && s_clients[i].fd == fd) {
            s_clients[i].used = false;
            s_clients[i].fd = -1;
            s_clients[i].task = NULL;
        }
    }
    portEXIT_CRITICAL(&s_clients_mux);
    vTaskDelete(NULL);
}

static void ssh_task(void *arg)
{
    (void)arg;
    while (!s_stop) {
        fd_set rfds;
        struct timeval tv = {0, 200000};
        FD_ZERO(&rfds);
        FD_SET(s_listen_fd, &rfds);
        int r = select(s_listen_fd + 1, &rfds, NULL, NULL, &tv);
        if (r <= 0) {
            continue;
        }
        struct sockaddr_in addr;
        socklen_t alen = sizeof(addr);
        int cfd = accept(s_listen_fd, (struct sockaddr *)&addr, &alen);
        if (cfd < 0) {
            if (s_stop) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        int slot = -1;
        portENTER_CRITICAL(&s_clients_mux);
        for (int i = 0; i < SSH_MAX_CLIENTS; i++) {
            if (!s_clients[i].used) {
                s_clients[i].used = true;
                s_clients[i].fd = cfd;
                s_clients[i].task = NULL;
                slot = i;
                break;
            }
        }
        portEXIT_CRITICAL(&s_clients_mux);
        if (slot < 0) {
            ESP_LOGW(TAG, "too many SSH clients, rejecting connection");
            shutdown(cfd, SHUT_RDWR);
            close(cfd);
            continue;
        }
        int one = 1;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setsockopt(cfd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        struct timeval rcvto = {0, 200000};
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rcvto, sizeof(rcvto));
        struct timeval sndto = {1, 0};
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &sndto, sizeof(sndto));
        ESP_LOGI(TAG, "connection from %s", inet_ntoa(addr.sin_addr));
        TaskHandle_t th = NULL;
        if (xTaskCreate(ssh_client_task, "sshcli", 32768, (void *)(intptr_t)cfd, 5, &th) != pdPASS) {
            ESP_LOGE(TAG, "cannot create ssh client task");
            portENTER_CRITICAL(&s_clients_mux);
            s_clients[slot].used = false;
            s_clients[slot].fd = -1;
            portEXIT_CRITICAL(&s_clients_mux);
            shutdown(cfd, SHUT_RDWR);
            close(cfd);
            continue;
        }
        portENTER_CRITICAL(&s_clients_mux);
        if (s_clients[slot].used) {
            s_clients[slot].task = th;
        }
        portEXIT_CRITICAL(&s_clients_mux);
    }
    close(s_listen_fd);
    s_listen_fd = -1;
    s_running = false;
    s_task = NULL;
    vTaskDelete(NULL);
}

static esp_err_t ssh_svc_start(void)
{
    if (s_running) {
        return ESP_OK;
    }
    if (hostkey_load_or_generate() != 0) {
        return ESP_FAIL;
    }
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        return ESP_FAIL;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)s_port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind :%d failed errno=%d", s_port, errno);
        close(fd);
        return ESP_FAIL;
    }
    if (listen(fd, 4) != 0) {
        ESP_LOGE(TAG, "listen failed errno=%d", errno);
        close(fd);
        return ESP_FAIL;
    }
    if (!s_kex_lock) {
        s_kex_lock = xSemaphoreCreateMutex();
    }
    portENTER_CRITICAL(&s_clients_mux);
    for (int i = 0; i < SSH_MAX_CLIENTS; i++) {
        s_clients[i].used = false;
        s_clients[i].fd = -1;
        s_clients[i].task = NULL;
    }
    portEXIT_CRITICAL(&s_clients_mux);
    s_listen_fd = fd;
    s_stop = false;
    s_running = true;
    if (xTaskCreate(ssh_task, "ssh", 20480, NULL, 5, &s_task) != pdPASS) {
        s_running = false;
        close(fd);
        s_listen_fd = -1;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "SSH server listening on port %d, host key SHA256:%s", s_port, s_fp_b64);
    return ESP_OK;
}

static esp_err_t ssh_svc_stop(void)
{
    if (!s_running) {
        return ESP_OK;
    }
    s_stop = true;
    TaskHandle_t cur = xTaskGetCurrentTaskHandle();
    bool self = false;
    if (s_listen_fd >= 0) {
        shutdown(s_listen_fd, SHUT_RDWR);
    }
    portENTER_CRITICAL(&s_clients_mux);
    for (int i = 0; i < SSH_MAX_CLIENTS; i++) {
        if (s_clients[i].used) {
            if (s_clients[i].task == cur) {
                self = true;
            }
            shutdown(s_clients[i].fd, SHUT_RDWR);
        }
    }
    portEXIT_CRITICAL(&s_clients_mux);
    if (self) {
        /* called from an SSH session: remaining tasks will exit after current command */
        return ESP_OK;
    }
    for (int i = 0; i < 60 && (s_running || client_count() > 0); i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return ESP_OK;
}

static bool ssh_svc_running(void)
{
    return s_running;
}

esp_err_t ssh_init(void)
{
    /* port */
    nvs_handle_t h;
    uint16_t port = 22;
    if (nvs_open(SSH_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u16(h, "port", &port);
        nvs_close(h);
    }
    if (port == 0) {
        port = 22;
    }
    s_port = port;

    /* multi-user authentication table (creates admin/esp32s3 or migrates legacy ssh/pass) */
    auth_init();

    if (hostkey_load_or_generate() == 0) {
        ESP_LOGI(TAG, "host key fingerprint SHA256:%s", s_fp_b64);
    }

    static const svc_desc_t d = {
        .name = "ssh",
        .desc = "SSH-2 server (port 22/configured)",
        .start = ssh_svc_start,
        .stop = ssh_svc_stop,
        .is_running = ssh_svc_running,
        .default_enabled = true,
        .order = 40,
    };
    return svc_register(&d);
}
