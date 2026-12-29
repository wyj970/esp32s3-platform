#include "ed25519.h"

#include <stdlib.h>
#include <string.h>

#include "tweetnacl.h"

int ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t len, const uint8_t pk[32])
{
    if (len > (4u * 1024u * 1024u)) {
        return -1;
    }
    /* crypto_sign_open writes n = 64 + len bytes into m as scratch space */
    uint8_t *sm = (uint8_t *)malloc(64 + len);
    uint8_t *m = (uint8_t *)malloc(64 + len + 1);
    if (!sm || !m) {
        free(sm);
        free(m);
        return -2;
    }
    memcpy(sm, sig, 64);
    if (len) {
        memcpy(sm + 64, msg, len);
    }
    unsigned long long mlen = 0;
    int rc = crypto_sign_open(m, &mlen, sm, (unsigned long long)(64 + len), pk);
    free(m);
    free(sm);
    if (rc != 0 || mlen != (unsigned long long)len) {
        return -1;
    }
    return 0;
}
