// SHA-256 and HMAC-SHA256, for the portal's signed commands (control.h). On the board they are mbedtls's, in
// ../crypto_mbedtls.c; the host build has its own, in ../../host/crypto_host.c, and the tests hold it to the standard's
// examples and the protocol's shared vectors.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CRYPTO_SHA256_BYTES 32

// Both return false only when the board is out of memory, and out is then not to be used.
bool crypto_sha256(const void *data, size_t length, uint8_t out[CRYPTO_SHA256_BYTES]);

// HMAC-SHA256 of first followed by second, so a message in two parts needs no copy to join them. second may be empty.
bool crypto_hmac_sha256(const uint8_t *key, size_t key_length, const void *first, size_t first_length, const void *second,
                        size_t second_length, uint8_t out[CRYPTO_SHA256_BYTES]);
