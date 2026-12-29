#pragma once
#include <stddef.h>
#include <stdint.h>

/* returns 0 if the Ed25519 signature is valid over msg with public key pk */
int ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t len, const uint8_t pk[32]);
