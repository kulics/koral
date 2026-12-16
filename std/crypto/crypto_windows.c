#include <windows.h>
#include <bcrypt.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef _MSC_VER
#pragma comment(lib, "Bcrypt.lib")
#endif

typedef struct koral_hash_state {
    BCRYPT_ALG_HANDLE algorithm;
    BCRYPT_HASH_HANDLE hash;
    PUCHAR object;
} koral_hash_state;

static void destroy_hash_state(koral_hash_state *state) {
    if (!state) {
        return;
    }
    if (state->hash) {
        BCryptDestroyHash(state->hash);
    }
    if (state->algorithm) {
        BCryptCloseAlgorithmProvider(state->algorithm, 0);
    }
    free(state->object);
    free(state);
}

static koral_hash_state *create_hash_state(LPCWSTR algorithm_id) {
    koral_hash_state *state =
        (koral_hash_state *)calloc(1, sizeof(*state));
    if (!state) {
        return NULL;
    }
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
            &state->algorithm,
            algorithm_id,
            NULL,
            0
        ))) {
        destroy_hash_state(state);
        return NULL;
    }
    ULONG object_length = 0;
    ULONG result_length = 0;
    if (!BCRYPT_SUCCESS(BCryptGetProperty(
            state->algorithm,
            BCRYPT_OBJECT_LENGTH,
            (PUCHAR)&object_length,
            sizeof(object_length),
            &result_length,
            0
        )) ||
        result_length != sizeof(object_length) || object_length == 0) {
        destroy_hash_state(state);
        return NULL;
    }
    state->object = (PUCHAR)malloc(object_length);
    if (!state->object ||
        !BCRYPT_SUCCESS(BCryptCreateHash(
            state->algorithm,
            &state->hash,
            state->object,
            object_length,
            NULL,
            0,
            0
        ))) {
        destroy_hash_state(state);
        return NULL;
    }
    return state;
}

static int update_hash(void *opaque, const uint8_t *bytes, size_t length) {
    koral_hash_state *state = (koral_hash_state *)opaque;
    while (length > 0) {
        ULONG chunk = length > ULONG_MAX ? ULONG_MAX : (ULONG)length;
        if (!BCRYPT_SUCCESS(
                BCryptHashData(state->hash, (PUCHAR)bytes, chunk, 0)
            )) {
            return -1;
        }
        bytes += chunk;
        length -= chunk;
    }
    return 0;
}

void *__koral_sha1_new(void) {
    return create_hash_state(BCRYPT_SHA1_ALGORITHM);
}

int __koral_sha1_update(void *opaque, const uint8_t *bytes, size_t length) {
    return update_hash(opaque, bytes, length);
}

int __koral_sha1_finish(void *opaque, uint8_t out[20]) {
    koral_hash_state *state = (koral_hash_state *)opaque;
    return BCRYPT_SUCCESS(BCryptFinishHash(state->hash, out, 20, 0)) ? 0 : -1;
}

void __koral_sha1_free(void *opaque) {
    destroy_hash_state((koral_hash_state *)opaque);
}

void *__koral_sha256_new(void) {
    return create_hash_state(BCRYPT_SHA256_ALGORITHM);
}

int __koral_sha256_update(void *opaque, const uint8_t *bytes, size_t length) {
    return update_hash(opaque, bytes, length);
}

int __koral_sha256_finish(void *opaque, uint8_t out[32]) {
    koral_hash_state *state = (koral_hash_state *)opaque;
    return BCRYPT_SUCCESS(BCryptFinishHash(state->hash, out, 32, 0)) ? 0 : -1;
}

void __koral_sha256_free(void *opaque) {
    destroy_hash_state((koral_hash_state *)opaque);
}

void *__koral_sha512_new(void) {
    return create_hash_state(BCRYPT_SHA512_ALGORITHM);
}

int __koral_sha512_update(void *opaque, const uint8_t *bytes, size_t length) {
    return update_hash(opaque, bytes, length);
}

int __koral_sha512_finish(void *opaque, uint8_t out[64]) {
    koral_hash_state *state = (koral_hash_state *)opaque;
    return BCRYPT_SUCCESS(BCryptFinishHash(state->hash, out, 64, 0)) ? 0 : -1;
}

void __koral_sha512_free(void *opaque) {
    destroy_hash_state((koral_hash_state *)opaque);
}

static int hmac(
    LPCWSTR algorithm_id,
    const uint8_t *key,
    size_t key_length,
    const uint8_t *message,
    size_t message_length,
    uint8_t *out,
    ULONG output_length
) {
    if (key_length > ULONG_MAX) {
        return -1;
    }
    BCRYPT_ALG_HANDLE algorithm = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
            &algorithm,
            algorithm_id,
            NULL,
            BCRYPT_ALG_HANDLE_HMAC_FLAG
        ))) {
        return -1;
    }
    ULONG object_length = 0;
    ULONG result_length = 0;
    if (!BCRYPT_SUCCESS(BCryptGetProperty(
            algorithm,
            BCRYPT_OBJECT_LENGTH,
            (PUCHAR)&object_length,
            sizeof(object_length),
            &result_length,
            0
        )) ||
        result_length != sizeof(object_length) || object_length == 0) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
        return -1;
    }
    PUCHAR object = (PUCHAR)malloc(object_length);
    if (!object) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
        return -1;
    }
    int result = -1;
    if (BCRYPT_SUCCESS(BCryptCreateHash(
            algorithm,
            &hash,
            object,
            object_length,
            (PUCHAR)key,
            (ULONG)key_length,
            0
        ))) {
        while (message_length > 0) {
            ULONG chunk =
                message_length > ULONG_MAX ? ULONG_MAX : (ULONG)message_length;
            if (!BCRYPT_SUCCESS(
                    BCryptHashData(hash, (PUCHAR)message, chunk, 0)
                )) {
                goto cleanup;
            }
            message += chunk;
            message_length -= chunk;
        }
        if (BCRYPT_SUCCESS(BCryptFinishHash(hash, out, output_length, 0))) {
            result = 0;
        }
    }
cleanup:
    if (hash) {
        BCryptDestroyHash(hash);
    }
    free(object);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return result;
}

int __koral_hmac_sha256(
    const uint8_t *key,
    size_t key_length,
    const uint8_t *message,
    size_t message_length,
    uint8_t out[32]
) {
    return hmac(
        BCRYPT_SHA256_ALGORITHM,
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
        BCRYPT_SHA512_ALGORITHM,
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
