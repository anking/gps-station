// core/crypto.h on the board, with mbedtls
#include "crypto.h"

#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

bool crypto_sha256(const void *data, size_t length, uint8_t out[CRYPTO_SHA256_BYTES])
{
    return mbedtls_sha256(data, length, out, 0) == 0;
}

bool crypto_hmac_sha256(const uint8_t *key, size_t key_length, const void *first, size_t first_length, const void *second,
                        size_t second_length, uint8_t out[CRYPTO_SHA256_BYTES])
{
    mbedtls_md_context_t context;
    mbedtls_md_init(&context);
    bool ok = mbedtls_md_setup(&context, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) == 0
        && mbedtls_md_hmac_starts(&context, key, key_length) == 0
        && mbedtls_md_hmac_update(&context, first, first_length) == 0
        && (second_length == 0 || mbedtls_md_hmac_update(&context, second, second_length) == 0)
        && mbedtls_md_hmac_finish(&context, out) == 0;
    mbedtls_md_free(&context);
    return ok;
}
