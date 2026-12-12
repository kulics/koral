#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>

void *__koral_sha256_new(void) {
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context) {
        return NULL;
    }
    if (EVP_DigestInit_ex(context, EVP_sha256(), NULL) != 1) {
        EVP_MD_CTX_free(context);
        return NULL;
    }
    return context;
}

int __koral_sha256_update(void *opaque, const uint8_t *bytes, size_t length) {
    return EVP_DigestUpdate((EVP_MD_CTX *)opaque, bytes, length) == 1 ? 0 : -1;
}

int __koral_sha256_finish(void *opaque, uint8_t out[32]) {
    unsigned int length = 0;
    return EVP_DigestFinal_ex((EVP_MD_CTX *)opaque, out, &length) == 1 &&
                   length == 32
               ? 0
               : -1;
}

void __koral_sha256_free(void *opaque) {
    EVP_MD_CTX_free((EVP_MD_CTX *)opaque);
}

int __koral_hmac_sha256(
    const uint8_t *key,
    size_t key_length,
    const uint8_t *message,
    size_t message_length,
    uint8_t out[32]
) {
    if (key_length > INT_MAX) {
        return -1;
    }
    unsigned int length = 0;
    return HMAC(
               EVP_sha256(),
               key,
               (int)key_length,
               message,
               message_length,
               out,
               &length
           ) &&
                   length == 32
               ? 0
               : -1;
}

int __koral_constant_time_equal(
    const uint8_t *left,
    size_t left_length,
    const uint8_t *right,
    size_t right_length
) {
    if (left_length != right_length) {
        return 0;
    }
    volatile uint8_t difference = 0;
    for (size_t i = 0; i < left_length; ++i) {
        difference = (uint8_t)(difference | (left[i] ^ right[i]));
    }
    return difference == 0;
}
