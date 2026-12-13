#include <windows.h>
#include <normaliz.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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

static WCHAR *utf8_to_wide(const uint8_t *input, size_t length, int *wide_length) {
    WCHAR *wide;
    int result;
    if (length > INT32_MAX) {
        return NULL;
    }
    result = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)input, (int)length, NULL, 0
    );
    if (result <= 0) {
        return NULL;
    }
    wide = (WCHAR *)malloc(((size_t)result + 1) * sizeof(*wide));
    if (wide == NULL) {
        return NULL;
    }
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)input, (int)length,
            wide, result
        ) != result) {
        free(wide);
        return NULL;
    }
    wide[result] = L'\0';
    *wide_length = result;
    return wide;
}

static uint8_t *wide_to_utf8(const WCHAR *wide, int length, size_t *utf8_length) {
    uint8_t *output;
    int needed = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wide, length, NULL, 0, NULL, NULL
    );
    if (needed < 0) {
        return NULL;
    }
    output = (uint8_t *)malloc((size_t)needed + 1);
    if (output == NULL) {
        return NULL;
    }
    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, wide, length,
            (char *)output, needed, NULL, NULL
        ) != needed) {
        free(output);
        return NULL;
    }
    output[needed] = 0;
    *utf8_length = (size_t)needed;
    return output;
}

static int normaliz_convert(
    int to_unicode,
    const WCHAR *input,
    int input_length,
    WCHAR **output,
    int *output_length
) {
    WCHAR *buffer;
    int needed;
    DWORD flags = IDN_USE_STD3_ASCII_RULES;
    *output = NULL;
    *output_length = 0;
    needed = to_unicode
        ? IdnToUnicode(flags, input, input_length, NULL, 0)
        : IdnToAscii(flags, input, input_length, NULL, 0);
    if (needed <= 0) {
        DWORD error = GetLastError();
        if (error == ERROR_INVALID_NAME) {
            return KORAL_IDNA_INVALID_CODE_POINT;
        }
        return KORAL_IDNA_BACKEND_FAILURE;
    }
    buffer = (WCHAR *)malloc(((size_t)needed + 1) * sizeof(*buffer));
    if (buffer == NULL) {
        return KORAL_IDNA_BACKEND_FAILURE;
    }
    *output_length = to_unicode
        ? IdnToUnicode(flags, input, input_length, buffer, needed + 1)
        : IdnToAscii(flags, input, input_length, buffer, needed + 1);
    if (*output_length <= 0 || *output_length > needed) {
        free(buffer);
        *output_length = 0;
        return GetLastError() == ERROR_INVALID_NAME
            ? KORAL_IDNA_INVALID_CODE_POINT
            : KORAL_IDNA_BACKEND_FAILURE;
    }
    buffer[*output_length] = L'\0';
    *output = buffer;
    return KORAL_IDNA_OK;
}

static int validate_ascii_dns_name(const WCHAR *ascii, int length) {
    int label_length = 0;
    int index;
    if (length == 0) {
        return KORAL_IDNA_EMPTY_LABEL;
    }
    for (index = 0; index < length; ++index) {
        if (ascii[index] == L'.') {
            if (label_length == 0 && index + 1 != length) {
                return KORAL_IDNA_EMPTY_LABEL;
            }
            if (label_length > 63) {
                return KORAL_IDNA_LABEL_TOO_LONG;
            }
            label_length = 0;
        } else {
            ++label_length;
        }
    }
    if (label_length > 63) {
        return KORAL_IDNA_LABEL_TOO_LONG;
    }
    if (length > 254 || (length == 254 && ascii[length - 1] != L'.')) {
        return KORAL_IDNA_DOMAIN_TOO_LONG;
    }
    return KORAL_IDNA_OK;
}

static int convert_windows(
    const uint8_t *input,
    size_t input_length,
    int to_unicode,
    uint8_t **output,
    uint64_t *output_length
) {
    WCHAR *wide = NULL;
    WCHAR *ascii = NULL;
    WCHAR *converted = NULL;
    int wide_length;
    int ascii_length;
    int converted_length;
    size_t bytes;
    int result;

    *output = NULL;
    *output_length = 0;
    wide = utf8_to_wide(input, input_length, &wide_length);
    if (wide == NULL) {
        return GetLastError() == ERROR_NOT_ENOUGH_MEMORY
            ? KORAL_IDNA_BACKEND_FAILURE
            : KORAL_IDNA_INVALID_CODE_POINT;
    }

    result = normaliz_convert(0, wide, wide_length, &ascii, &ascii_length);
    if (result != KORAL_IDNA_OK) {
        free(wide);
        return result;
    }
    result = validate_ascii_dns_name(ascii, ascii_length);
    if (result != KORAL_IDNA_OK) {
        free(ascii);
        free(wide);
        return result;
    }
    if (!to_unicode) {
        converted = ascii;
        converted_length = ascii_length;
    } else {
        free(ascii);
        result = normaliz_convert(1, wide, wide_length, &converted, &converted_length);
        free(wide);
        if (result != KORAL_IDNA_OK) {
            return result;
        }
        wide = NULL;
    }
    if (wide != NULL) {
        free(wide);
    }
    *output = wide_to_utf8(converted, converted_length, &bytes);
    free(converted);
    if (*output == NULL) {
        return KORAL_IDNA_BACKEND_FAILURE;
    }
    *output_length = (uint64_t)bytes;
    return KORAL_IDNA_OK;
}

int __koral_idna_to_ascii(
    const uint8_t *input,
    size_t input_length,
    uint8_t **output,
    uint64_t *output_length
) {
    return convert_windows(input, input_length, 0, output, output_length);
}

int __koral_idna_to_unicode(
    const uint8_t *input,
    size_t input_length,
    uint8_t **output,
    uint64_t *output_length
) {
    return convert_windows(input, input_length, 1, output, output_length);
}

void __koral_idna_release(uint8_t *output) {
    free(output);
}
