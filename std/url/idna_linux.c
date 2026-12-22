#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * The Koral Linux shim intentionally carries only the stable libidn2 ABI
 * surface it uses. This keeps URL consumers dependent on the runtime soname
 * (libidn2.so.0), not the distribution's -dev header package.
 */
enum {
    IDN2_OK = 0,
    IDN2_ENCODING_ERROR = -200,
    IDN2_PUNYCODE_BAD_INPUT = -202,
    IDN2_PUNYCODE_BIG_OUTPUT = -203,
    IDN2_PUNYCODE_OVERFLOW = -204,
    IDN2_TOO_BIG_DOMAIN = -205,
    IDN2_TOO_BIG_LABEL = -206,
    IDN2_INVALID_ALABEL = -207,
    IDN2_UALABEL_MISMATCH = -208,
    IDN2_NOT_NFC = -300,
    IDN2_2HYPHEN = -301,
    IDN2_HYPHEN_STARTEND = -302,
    IDN2_LEADING_COMBINING = -303,
    IDN2_DISALLOWED = -304,
    IDN2_CONTEXTJ = -305,
    IDN2_CONTEXTJ_NO_RULE = -306,
    IDN2_CONTEXTO = -307,
    IDN2_CONTEXTO_NO_RULE = -308,
    IDN2_UNASSIGNED = -309,
    IDN2_BIDI = -310,
    IDN2_INVALID_TRANSITIONAL = -312,
    IDN2_INVALID_NONTRANSITIONAL = -313,
    IDN2_ALABEL_ROUNDTRIP_FAILED = -314
};

enum {
    IDN2_NFC_INPUT = 1,
    IDN2_ALABEL_ROUNDTRIP = 2,
    IDN2_NONTRANSITIONAL = 8,
    IDN2_USE_STD3_ASCII_RULES = 32
};

extern int idn2_lookup_u8(const uint8_t *src, uint8_t **lookupname, int flags);
extern int idn2_to_unicode_8z8z(const char *input, char **output, int flags);
extern void idn2_free(void *ptr);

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

static int classify_idn2_error(int code) {
    switch (code) {
        case IDN2_TOO_BIG_DOMAIN:
            return KORAL_IDNA_DOMAIN_TOO_LONG;
        case IDN2_TOO_BIG_LABEL:
            return KORAL_IDNA_LABEL_TOO_LONG;
        case IDN2_2HYPHEN:
        case IDN2_HYPHEN_STARTEND:
            return KORAL_IDNA_INVALID_HYPHEN;
        case IDN2_LEADING_COMBINING:
            return KORAL_IDNA_LEADING_COMBINING;
        case IDN2_DISALLOWED:
        case IDN2_ENCODING_ERROR:
        case IDN2_NOT_NFC:
        case IDN2_UNASSIGNED:
            return KORAL_IDNA_INVALID_CODE_POINT;
        case IDN2_PUNYCODE_BAD_INPUT:
        case IDN2_PUNYCODE_BIG_OUTPUT:
        case IDN2_PUNYCODE_OVERFLOW:
        case IDN2_INVALID_ALABEL:
        case IDN2_UALABEL_MISMATCH:
        case IDN2_INVALID_TRANSITIONAL:
        case IDN2_INVALID_NONTRANSITIONAL:
        case IDN2_ALABEL_ROUNDTRIP_FAILED:
            return KORAL_IDNA_INVALID_PUNYCODE;
        case IDN2_BIDI:
            return KORAL_IDNA_BIDI;
        case IDN2_CONTEXTJ:
        case IDN2_CONTEXTJ_NO_RULE:
        case IDN2_CONTEXTO:
        case IDN2_CONTEXTO_NO_RULE:
            return KORAL_IDNA_INVALID_CONTEXT;
        default:
            return KORAL_IDNA_BACKEND_FAILURE;
    }
}

static int convert_idn2(
    const uint8_t *input,
    size_t input_length,
    int to_unicode,
    uint8_t **output,
    uint64_t *output_length
) {
    uint8_t *ascii = NULL;
    uint8_t *text = NULL;
    const int flags =
        IDN2_NONTRANSITIONAL |
        IDN2_ALABEL_ROUNDTRIP |
        IDN2_USE_STD3_ASCII_RULES;
    int result;

    *output = NULL;
    *output_length = 0;
    if (input_length == 0) {
        return KORAL_IDNA_EMPTY_LABEL;
    }
    text = (uint8_t *)malloc(input_length + 1);
    if (text == NULL) {
        return KORAL_IDNA_BACKEND_FAILURE;
    }
    memcpy(text, input, input_length);
    text[input_length] = 0;

    result = idn2_lookup_u8(text, &ascii, flags);
    if (result != IDN2_OK) {
        free(text);
        return classify_idn2_error(result);
    }

    if (!to_unicode) {
        *output = ascii;
        *output_length = (uint64_t)strlen((const char *)ascii);
        free(text);
        return KORAL_IDNA_OK;
    }

    /* idn2_to_unicode decodes ACE labels but intentionally does not perform
       all lookup validation, so the ASCII round trip above is mandatory. */
    idn2_free(ascii);
    result = idn2_to_unicode_8z8z((const char *)text, (char **)output, flags);
    free(text);
    if (result != IDN2_OK) {
        if (*output != NULL) {
            idn2_free(*output);
            *output = NULL;
        }
        return classify_idn2_error(result);
    }
    *output_length = (uint64_t)strlen((const char *)*output);
    return KORAL_IDNA_OK;
}

int __koral_idna_to_ascii(
    const uint8_t *input,
    size_t input_length,
    uint8_t **output,
    uint64_t *output_length
) {
    return convert_idn2(input, input_length, 0, output, output_length);
}

int __koral_idna_to_unicode(
    const uint8_t *input,
    size_t input_length,
    uint8_t **output,
    uint64_t *output_length
) {
    return convert_idn2(input, input_length, 1, output, output_length);
}

void __koral_idna_release(uint8_t *output) {
    idn2_free(output);
}
