#include <CommonCrypto/CommonDigest.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>

void *__koral_sha1_new(void) {
    CC_SHA1_CTX *state = (CC_SHA1_CTX *)malloc(sizeof(*state));
    if (state && !CC_SHA1_Init(state)) {
        free(state);
        return NULL;
    }
    return state;
}

int __koral_sha1_update(void *opaque, const uint8_t *bytes, size_t length) {
    while (length > 0) {
        CC_LONG chunk = length > UINT32_MAX ? UINT32_MAX : (CC_LONG)length;
        if (!CC_SHA1_Update((CC_SHA1_CTX *)opaque, bytes, chunk)) {
            return -1;
        }
        bytes += chunk;
        length -= chunk;
    }
    return 0;
}

int __koral_sha1_finish(void *opaque, uint8_t out[20]) {
    return CC_SHA1_Final(out, (CC_SHA1_CTX *)opaque) ? 0 : -1;
}

void __koral_sha1_free(void *opaque) {
    free(opaque);
}

void *__koral_sha256_new(void) {
    CC_SHA256_CTX *state = (CC_SHA256_CTX *)malloc(sizeof(*state));
    if (state && !CC_SHA256_Init(state)) {
        free(state);
        return NULL;
    }
    return state;
}

int __koral_sha256_update(void *opaque, const uint8_t *bytes, size_t length) {
    while (length > 0) {
        CC_LONG chunk = length > UINT32_MAX ? UINT32_MAX : (CC_LONG)length;
        if (!CC_SHA256_Update((CC_SHA256_CTX *)opaque, bytes, chunk)) {
            return -1;
        }
        bytes += chunk;
        length -= chunk;
    }
    return 0;
}

int __koral_sha256_finish(void *opaque, uint8_t out[32]) {
    return CC_SHA256_Final(out, (CC_SHA256_CTX *)opaque) ? 0 : -1;
}

void __koral_sha256_free(void *opaque) {
    free(opaque);
}

void *__koral_sha512_new(void) {
    CC_SHA512_CTX *state = (CC_SHA512_CTX *)malloc(sizeof(*state));
    if (state && !CC_SHA512_Init(state)) {
        free(state);
        return NULL;
    }
    return state;
}

int __koral_sha512_update(void *opaque, const uint8_t *bytes, size_t length) {
    while (length > 0) {
        CC_LONG chunk = length > UINT32_MAX ? UINT32_MAX : (CC_LONG)length;
        if (!CC_SHA512_Update((CC_SHA512_CTX *)opaque, bytes, chunk)) {
            return -1;
        }
        bytes += chunk;
        length -= chunk;
    }
    return 0;
}

int __koral_sha512_finish(void *opaque, uint8_t out[64]) {
    return CC_SHA512_Final(out, (CC_SHA512_CTX *)opaque) ? 0 : -1;
}

void __koral_sha512_free(void *opaque) {
    free(opaque);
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
