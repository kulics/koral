#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>

static void *digest_new(const EVP_MD *algorithm) {
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context) {
        return NULL;
    }
    if (EVP_DigestInit_ex(context, algorithm, NULL) != 1) {
        EVP_MD_CTX_free(context);
        return NULL;
    }
    return context;
}

static int digest_finish(
    void *opaque,
    uint8_t *out,
    unsigned int expected_length
) {
    unsigned int length = 0;
    return EVP_DigestFinal_ex((EVP_MD_CTX *)opaque, out, &length) == 1 &&
                   length == expected_length
               ? 0
               : -1;
}

static int hmac(
    const EVP_MD *algorithm,
    const uint8_t *key,
    size_t key_length,
    const uint8_t *message,
    size_t message_length,
    uint8_t *out,
    unsigned int expected_length
) {
    if (key_length > INT_MAX) {
        return -1;
    }
    unsigned int length = 0;
    return HMAC(
               algorithm,
               key,
               (int)key_length,
               message,
               message_length,
               out,
               &length
           ) &&
                   length == expected_length
               ? 0
               : -1;
}

void *__koral_sha1_new(void) {
    return digest_new(EVP_sha1());
}

int __koral_sha1_update(void *opaque, const uint8_t *bytes, size_t length) {
    return EVP_DigestUpdate((EVP_MD_CTX *)opaque, bytes, length) == 1 ? 0 : -1;
}

int __koral_sha1_finish(void *opaque, uint8_t out[20]) {
    return digest_finish(opaque, out, 20);
}

void __koral_sha1_free(void *opaque) {
    EVP_MD_CTX_free((EVP_MD_CTX *)opaque);
}

void *__koral_sha256_new(void) {
    return digest_new(EVP_sha256());
}

int __koral_sha256_update(void *opaque, const uint8_t *bytes, size_t length) {
    return EVP_DigestUpdate((EVP_MD_CTX *)opaque, bytes, length) == 1 ? 0 : -1;
}

int __koral_sha256_finish(void *opaque, uint8_t out[32]) {
    return digest_finish(opaque, out, 32);
}

void __koral_sha256_free(void *opaque) {
    EVP_MD_CTX_free((EVP_MD_CTX *)opaque);
}

void *__koral_sha512_new(void) {
    return digest_new(EVP_sha512());
}

int __koral_sha512_update(void *opaque, const uint8_t *bytes, size_t length) {
    return EVP_DigestUpdate((EVP_MD_CTX *)opaque, bytes, length) == 1 ? 0 : -1;
}

int __koral_sha512_finish(void *opaque, uint8_t out[64]) {
    return digest_finish(opaque, out, 64);
}

void __koral_sha512_free(void *opaque) {
    EVP_MD_CTX_free((EVP_MD_CTX *)opaque);
}

int __koral_hmac_sha256(
    const uint8_t *key,
    size_t key_length,
    const uint8_t *message,
    size_t message_length,
    uint8_t out[32]
) {
    return hmac(
        EVP_sha256(),
        key,
        key_length,
        message,
        message_length,
        out,
        32
    );
}

int __koral_hmac_sha512(
    const uint8_t *key,
    size_t key_length,
    const uint8_t *message,
    size_t message_length,
    uint8_t out[64]
) {
    return hmac(
        EVP_sha512(),
        key,
        key_length,
        message,
        message_length,
        out,
        64
    );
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
