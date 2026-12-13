#include <stdint.h>
#include <stdlib.h>
#include <limits.h>
#include <unicode/uidna.h>

/* The error codes form the Koral public IdnaErrorKind ABI. */
enum {
    KORAL_IDNA_OK = 0,
    KORAL_IDNA_EMPTY_LABEL = 1,
    KORAL_IDNA_LABEL_TOO_LONG = 2,
    KORAL_IDNA_DOMAIN_TOO_LONG = 3,
    KORAL_IDNA_INVALID_HYPHEN = 4,
    KORAL_IDNA_LEADING_COMBINING = 5,
    KORAL_IDNA_INVALID_CODE_POINT = 6,
    KORAL_IDNA_INVALID_PUNYCODE = 7,
    KORAL_IDNA_BIDI = 8,
    KORAL_IDNA_INVALID_CONTEXT = 9,
    KORAL_IDNA_BACKEND_FAILURE = 10
};

static int classify_uidna_error(uint32_t errors) {
    if (errors & UIDNA_ERROR_DOMAIN_NAME_TOO_LONG) {
        return KORAL_IDNA_DOMAIN_TOO_LONG;
    }
    if (errors & UIDNA_ERROR_LABEL_TOO_LONG) {
        return KORAL_IDNA_LABEL_TOO_LONG;
    }
    if (errors & UIDNA_ERROR_EMPTY_LABEL) {
        return KORAL_IDNA_EMPTY_LABEL;
    }
    if (errors & UIDNA_ERROR_BIDI) {
        return KORAL_IDNA_BIDI;
    }
    if (errors & (UIDNA_ERROR_PUNYCODE | UIDNA_ERROR_INVALID_ACE_LABEL)) {
        return KORAL_IDNA_INVALID_PUNYCODE;
    }
    if (errors & (UIDNA_ERROR_CONTEXTJ | UIDNA_ERROR_CONTEXTO_PUNCTUATION |
                  UIDNA_ERROR_CONTEXTO_DIGITS)) {
        return KORAL_IDNA_INVALID_CONTEXT;
    }
    if (errors & UIDNA_ERROR_LEADING_COMBINING_MARK) {
        return KORAL_IDNA_LEADING_COMBINING;
    }
    if (errors & (UIDNA_ERROR_LEADING_HYPHEN | UIDNA_ERROR_TRAILING_HYPHEN |
                  UIDNA_ERROR_HYPHEN_3_4 | UIDNA_ERROR_LABEL_HAS_DOT)) {
        return KORAL_IDNA_INVALID_HYPHEN;
    }
    if (errors & UIDNA_ERROR_DISALLOWED) {
        return KORAL_IDNA_INVALID_CODE_POINT;
    }
    return KORAL_IDNA_BACKEND_FAILURE;
}

static int convert_icu(
    const uint8_t *input,
    size_t input_length,
    int to_unicode,
    uint8_t **output,
    uint64_t *output_length
) {
    UErrorCode status = U_ZERO_ERROR;
    const uint32_t options =
        UIDNA_DEFAULT |
        UIDNA_USE_STD3_RULES |
        UIDNA_CHECK_BIDI |
        UIDNA_CHECK_CONTEXTJ |
        UIDNA_CHECK_CONTEXTO;
    UIDNAInfo info = UIDNA_INFO_INITIALIZER;
    UIDNA *idna;
    int32_t needed;

    *output = NULL;
    *output_length = 0;
    if (input_length > INT32_MAX) {
        return KORAL_IDNA_DOMAIN_TOO_LONG;
    }

    idna = uidna_openUTS46(options, &status);
    if (U_FAILURE(status) || idna == NULL) {
        return KORAL_IDNA_BACKEND_FAILURE;
    }

    if (to_unicode) {
        needed = uidna_nameToASCII_UTF8(
            idna, (const char *)input, (int32_t)input_length,
            NULL, 0, &info, &status
        );
    } else {
        needed = uidna_nameToASCII_UTF8(
            idna, (const char *)input, (int32_t)input_length,
            NULL, 0, &info, &status
        );
    }
    if (info.errors != 0) {
        int result = classify_uidna_error(info.errors);
        uidna_close(idna);
        return result;
    }
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        uidna_close(idna);
        return status == U_INVALID_CHAR_FOUND
            ? KORAL_IDNA_INVALID_CODE_POINT
            : KORAL_IDNA_BACKEND_FAILURE;
    }
    if (needed < 0) {
        uidna_close(idna);
        return KORAL_IDNA_BACKEND_FAILURE;
    }

    /* ToUnicode is performed only after ToASCII has proved DNS validity. */
    if (to_unicode) {
        info = (UIDNAInfo)UIDNA_INFO_INITIALIZER;
        status = U_ZERO_ERROR;
        needed = uidna_nameToUnicodeUTF8(
            idna, (const char *)input, (int32_t)input_length,
            NULL, 0, &info, &status
        );
        if (info.errors != 0) {
            int result = classify_uidna_error(info.errors);
            uidna_close(idna);
            return result;
        }
        if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
            uidna_close(idna);
            return KORAL_IDNA_BACKEND_FAILURE;
        }
    }

    *output = (uint8_t *)malloc((size_t)needed + 1);
    if (*output == NULL) {
        uidna_close(idna);
        return KORAL_IDNA_BACKEND_FAILURE;
    }

    info = (UIDNAInfo)UIDNA_INFO_INITIALIZER;
    status = U_ZERO_ERROR;
    if (to_unicode) {
        needed = uidna_nameToUnicodeUTF8(
            idna, (const char *)input, (int32_t)input_length,
            (char *)*output, needed + 1, &info, &status
        );
    } else {
        needed = uidna_nameToASCII_UTF8(
            idna, (const char *)input, (int32_t)input_length,
            (char *)*output, needed + 1, &info, &status
        );
    }
    if (U_FAILURE(status) || info.errors != 0) {
        int result = info.errors != 0
            ? classify_uidna_error(info.errors)
            : KORAL_IDNA_BACKEND_FAILURE;
        free(*output);
        *output = NULL;
        uidna_close(idna);
        return result;
    }
    (*output)[needed] = 0;
    *output_length = (uint64_t)needed;
    uidna_close(idna);
    return KORAL_IDNA_OK;
}

int __koral_idna_to_ascii(
    const uint8_t *input,
    size_t input_length,
    uint8_t **output,
    uint64_t *output_length
) {
    return convert_icu(input, input_length, 0, output, output_length);
}

int __koral_idna_to_unicode(
    const uint8_t *input,
    size_t input_length,
    uint8_t **output,
    uint64_t *output_length
) {
    return convert_icu(input, input_length, 1, output, output_length);
}

void __koral_idna_release(uint8_t *output) {
    free(output);
}
