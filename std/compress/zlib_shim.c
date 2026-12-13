#include <stdint.h>
#include <stdlib.h>

#ifndef _WIN32
#include <zlib.h>
#endif

typedef struct {
#ifndef _WIN32
    z_stream stream;
    int compressing;
#endif
} koral_zlib_state;

int __koral_zlib_available(void) {
#ifdef _WIN32
    return 0;
#else
    return 1;
#endif
}

void *__koral_zlib_new(int format, int compressing, int level) {
#ifdef _WIN32
    (void)format;
    (void)compressing;
    (void)level;
    return NULL;
#else
    koral_zlib_state *state = (koral_zlib_state *)calloc(1, sizeof(*state));
    if (state == NULL) {
        return NULL;
    }
    state->compressing = compressing;
    int window_bits = format == 1 ? 15 + 16 : 15;
    int result;
    if (compressing) {
        result = deflateInit2(
            &state->stream,
            level,
            Z_DEFLATED,
            window_bits,
            8,
            Z_DEFAULT_STRATEGY
        );
    } else {
        result = inflateInit2(&state->stream, window_bits);
    }
    if (result != Z_OK) {
        free(state);
        return NULL;
    }
    return state;
#endif
}

int __koral_zlib_process(
    void *opaque,
    const uint8_t *input,
    size_t input_length,
    uint8_t *output,
    size_t output_length,
    size_t *consumed,
    size_t *produced,
    int flush
) {
#ifdef _WIN32
    (void)opaque;
    (void)input;
    (void)input_length;
    (void)output;
    (void)output_length;
    (void)flush;
    if (consumed != NULL) {
        *consumed = 0;
    }
    if (produced != NULL) {
        *produced = 0;
    }
    return -100;
#else
    koral_zlib_state *state = (koral_zlib_state *)opaque;
    uInt input_chunk = input_length > UINT32_MAX ? UINT32_MAX : (uInt)input_length;
    uInt output_chunk = output_length > UINT32_MAX ? UINT32_MAX : (uInt)output_length;
    state->stream.next_in = (Bytef *)input;
    state->stream.avail_in = input_chunk;
    state->stream.next_out = output;
    state->stream.avail_out = output_chunk;

    int flush_mode = flush == 2 ? Z_FINISH : (flush == 1 ? Z_SYNC_FLUSH : Z_NO_FLUSH);
    int result = state->compressing
        ? deflate(&state->stream, flush_mode)
        : inflate(&state->stream, Z_NO_FLUSH);

    if (consumed != NULL) {
        *consumed = (size_t)input_chunk - state->stream.avail_in;
    }
    if (produced != NULL) {
        *produced = (size_t)output_chunk - state->stream.avail_out;
    }
    if (result == Z_OK) {
        return 0;
    }
    if (result == Z_STREAM_END) {
        return 1;
    }
    if (result == Z_BUF_ERROR) {
        return 2;
    }
    return -10 + result - Z_DATA_ERROR;
#endif
}

void __koral_zlib_free(void *opaque, int compressing) {
#ifdef _WIN32
    (void)opaque;
    (void)compressing;
#else
    koral_zlib_state *state = (koral_zlib_state *)opaque;
    if (state == NULL) {
        return;
    }
    if (compressing) {
        (void)deflateEnd(&state->stream);
    } else {
        (void)inflateEnd(&state->stream);
    }
    free(state);
#endif
}
