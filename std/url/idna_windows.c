#include <windows.h>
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
        if (!to_unicode && error == ERROR_INVALID_NAME) {
            return KORAL_IDNA_INVALID_CODE_POINT;
        }
        if (to_unicode && input_length >= 4
                && input[0] == L'x' && input[1] == L'n'
                && input[2] == L'-' && input[3] == L'-') {
            return KORAL_IDNA_INVALID_PUNYCODE;
        }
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
        if (to_unicode && input_length >= 4
                && input[0] == L'x' && input[1] == L'n'
                && input[2] == L'-' && input[3] == L'-') {
            return KORAL_IDNA_INVALID_PUNYCODE;
        }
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

static int validate_source_idna(const WCHAR *input, int length) {
    int index;
    int label_start = 0;
    int ascii_label_length = 0;
    int ascii_only_label = 1;
    int has_rtl = 0;
    int has_ascii_ltr = 0;
    for (index = 0; index <= length; ++index) {
        WCHAR ch = index < length ? input[index] : L'.';
        if (ch == L'.' || ch == L'\u3002' || ch == L'\uFF0E' || ch == L'\uFF61') {
            if (index == label_start
                    && !(index == length && index > 0
                         && (input[index - 1] == L'.'
                             || input[index - 1] == L'\u3002'
                             || input[index - 1] == L'\uFF0E'
                             || input[index - 1] == L'\uFF61'))) {
                return KORAL_IDNA_EMPTY_LABEL;
            }
            if (index > label_start) {
                if (ascii_only_label && ascii_label_length > 63) {
                    return KORAL_IDNA_LABEL_TOO_LONG;
                }
                if (input[label_start] == L'-' || input[index - 1] == L'-') {
                    return KORAL_IDNA_INVALID_HYPHEN;
                }
                if (has_rtl && has_ascii_ltr) {
                    return KORAL_IDNA_BIDI;
                }
            }
            label_start = index + 1;
            has_rtl = 0;
            has_ascii_ltr = 0;
            ascii_label_length = 0;
            ascii_only_label = 1;
            continue;
        }
        if (ch < 128) {
            ++ascii_label_length;
        } else {
            ascii_only_label = 0;
        }
        if (index == label_start && (
                (ch >= 0x0300 && ch <= 0x036F)
                || (ch >= 0x1AB0 && ch <= 0x1AFF)
                || (ch >= 0x1DC0 && ch <= 0x1DFF)
                || (ch >= 0x20D0 && ch <= 0x20FF)
                || (ch >= 0xFE20 && ch <= 0xFE2F)
            )) {
            return KORAL_IDNA_LEADING_COMBINING;
        }
        if (ch == 0x200C || ch == 0x200D) {
            return KORAL_IDNA_INVALID_CONTEXT;
        }
        if (ch == 0 || (ch >= 0xE000 && ch <= 0xF8FF)) {
            return KORAL_IDNA_INVALID_CODE_POINT;
        }
        if (ch >= 0x0590 && ch <= 0x08FF) {
            has_rtl = 1;
        } else if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z')) {
            has_ascii_ltr = 1;
        }
    }
    return KORAL_IDNA_OK;
}

static uint32_t punycode_adapt(uint32_t delta, uint32_t points, int first) {
    uint32_t k;
    delta = first ? delta / 700 : delta / 2;
    delta += delta / points;
    for (k = 0; delta > 455; k += 36) {
        delta /= 35;
    }
    return k + 36 * delta / (delta + 38);
}

static int punycode_encode_nontransitional(
    const WCHAR *input,
    int length,
    WCHAR **output,
    int *output_length
) {
    static const WCHAR alphabet[] = L"abcdefghijklmnopqrstuvwxyz0123456789";
    uint32_t codepoints[2048];
    WCHAR encoded[4096];
    uint32_t points = 0;
    uint32_t basic_count = 0;
    int index;
    int out = 0;
    uint32_t handled;
    int has_deviation = 0;
    uint32_t n = 128;
    uint32_t delta = 0;
    uint32_t h;
    uint32_t bias = 72;

    for (index = 0; index < length; ++index) {
        uint32_t cp = (uint16_t)input[index];
        if (cp >= 0xD800 && cp <= 0xDBFF && index + 1 < length) {
            uint32_t low = (uint16_t)input[index + 1];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                ++index;
            }
        }
        if (cp == 0x1E9E) cp = 0x00DF;
        if (cp >= 'A' && cp <= 'Z') cp += 'a' - 'A';
        if (cp == 0x00DF || cp == 0x03C2 || cp == 0x1E9E) has_deviation = 1;
        codepoints[points++] = cp;
    }
    if (!has_deviation) return 0;
    if (points >= 2048) return KORAL_IDNA_DOMAIN_TOO_LONG;

    for (index = 0; index < (int)points; ++index) {
        if (codepoints[index] < 128) {
            ++basic_count;
            encoded[out++] = (WCHAR)codepoints[index];
        }
    }
    h = basic_count;
    if (basic_count > 0) encoded[out++] = L'-';

    while (h < points) {
        uint32_t m = UINT32_MAX;
        uint32_t i;
        uint32_t handled;
        uint32_t q;
        for (i = 0; i < points; ++i) {
            if (codepoints[i] >= n && codepoints[i] < m) m = codepoints[i];
        }
        if (m == UINT32_MAX) return KORAL_IDNA_INVALID_CODE_POINT;
        delta += (m - n) * (h + 1);
        n = m;
        for (i = 0; i < points; ++i) {
            uint32_t cp = codepoints[i];
            if (cp < n) {
                ++delta;
            }
            if (cp == n) {
                q = delta;
                for (uint32_t k = 36;; k += 36) {
                    uint32_t t = k <= bias ? 1 : k >= bias + 26 ? 26 : k - bias;
                    uint32_t digit;
                    if (q < t) break;
                    digit = t + (q - t) % (36 - t);
                    encoded[out++] = alphabet[digit];
                    q = (q - t) / (36 - t);
                }
                encoded[out++] = alphabet[q];
                bias = punycode_adapt(delta, h + 1, h == basic_count);
                delta = 0;
                ++h;
            }
        }
        ++delta;
        ++n;
    }
    if (out + 4 >= (int)(sizeof(encoded) / sizeof(encoded[0]))) {
        return KORAL_IDNA_DOMAIN_TOO_LONG;
    }
    handled = out + 4;
    *output = (WCHAR *)malloc(((size_t)handled + 1) * sizeof(WCHAR));
    if (!*output) return KORAL_IDNA_BACKEND_FAILURE;
    (*output)[0] = L'x';
    (*output)[1] = L'n';
    (*output)[2] = L'-';
    (*output)[3] = L'-';
    memcpy(*output + 4, encoded, (size_t)out * sizeof(WCHAR));
    (*output)[handled] = 0;
    *output_length = (int)handled;
    return 1;
}

static int convert_nontransitional_ascii(
    const WCHAR *input,
    int length,
    WCHAR **output,
    int *output_length
) {
    WCHAR *parts = NULL;
    size_t capacity = (size_t)length + 64;
    size_t used = 0;
    int start = 0;
    int index;
    for (index = 0; index <= length; ++index) {
        int is_end = index == length;
        WCHAR separator = is_end ? L'\0' : input[index];
        if (!is_end && separator != L'.' && separator != 0x3002
                && separator != 0xFF0E && separator != 0xFF61) {
            continue;
        }
        if (is_end && start == length) break;
        WCHAR *ascii = NULL;
        int ascii_length = 0;
        int converted = punycode_encode_nontransitional(
            input + start, index - start, &ascii, &ascii_length
        );
        int result;
        if (converted < 0) return converted;
        if (converted == 0) {
            result = normaliz_convert(0, input + start, index - start, &ascii, &ascii_length);
            if (result != KORAL_IDNA_OK) return result;
        }
        if (!parts) {
            parts = (WCHAR *)malloc(capacity * sizeof(WCHAR));
            if (!parts) {
                free(ascii);
                return KORAL_IDNA_BACKEND_FAILURE;
            }
        }
        if (used + (size_t)ascii_length + 2 > capacity) {
            capacity = (used + (size_t)ascii_length + 64) * 2;
            WCHAR *grown = (WCHAR *)realloc(parts, capacity * sizeof(WCHAR));
            if (!grown) {
                free(parts);
                free(ascii);
                return KORAL_IDNA_BACKEND_FAILURE;
            }
            parts = grown;
        }
        memcpy(parts + used, ascii, (size_t)ascii_length * sizeof(WCHAR));
        used += (size_t)ascii_length;
        free(ascii);
        if (!is_end) {
            parts[used++] = L'.';
        }
        start = index + 1;
    }
    parts[used] = 0;
    *output = parts;
    *output_length = (int)used;
    return KORAL_IDNA_OK;
}

static int punycode_decode_label(
    const WCHAR *input,
    int length,
    WCHAR **output,
    int *output_length
) {
    static const WCHAR alphabet[] = L"abcdefghijklmnopqrstuvwxyz0123456789";
    uint32_t codepoints[2048];
    uint32_t points = 0;
    uint32_t n = 128;
    uint32_t i = 0;
    uint32_t bias = 72;
    int delimiter = -1;
    int index;
    int input_index = 4;
    int utf16 = 0;
    WCHAR *out;

    for (index = length - 1; index >= 4; --index) {
        if (input[index] == L'-') {
            delimiter = index;
            break;
        }
    }
    for (index = 4; index < delimiter; ++index) {
        if (input[index] >= 128) return KORAL_IDNA_INVALID_PUNYCODE;
        codepoints[points++] = (uint32_t)input[index];
    }
    if (delimiter >= 0) input_index = delimiter + 1;
    else input_index = 4;

    while (input_index < length) {
        uint32_t old_i = i;
        uint32_t weight = 1;
        uint32_t k;
        for (k = 36; ; k += 36) {
            int pos;
            uint32_t digit = 0;
            WCHAR ch;
            uint32_t t;
            if (input_index >= length) return KORAL_IDNA_INVALID_PUNYCODE;
            ch = input[input_index++];
            for (pos = 0; pos < 36; ++pos) {
                if (alphabet[pos] == ch) {
                    digit = (uint32_t)pos;
                    break;
                }
            }
            if (pos == 36) return KORAL_IDNA_INVALID_PUNYCODE;
            if (digit > (UINT32_MAX - i) / weight) return KORAL_IDNA_INVALID_PUNYCODE;
            i += digit * weight;
            t = k <= bias ? 1 : k >= bias + 26 ? 26 : k - bias;
            if (digit < t) break;
            if (weight > UINT32_MAX / (36 - t)) return KORAL_IDNA_INVALID_PUNYCODE;
            weight *= 36 - t;
        }
        bias = punycode_adapt(i - old_i, points + 1, old_i == 0);
        n += i / (points + 1);
        i %= points + 1;
        if (n > 0x10FFFF || (n >= 0xD800 && n <= 0xDFFF)) {
            return KORAL_IDNA_INVALID_PUNYCODE;
        }
        if (points >= 2047) return KORAL_IDNA_DOMAIN_TOO_LONG;
        memmove(codepoints + i + 1, codepoints + i,
            (size_t)(points - i) * sizeof(codepoints[0]));
        codepoints[i] = n;
        ++points;
        ++i;
    }

    for (uint32_t p = 0; p < points; ++p) {
        utf16 += codepoints[p] > 0xFFFF ? 2 : 1;
    }
    out = (WCHAR *)malloc(((size_t)utf16 + 1) * sizeof(WCHAR));
    if (!out) return KORAL_IDNA_BACKEND_FAILURE;
    utf16 = 0;
    for (uint32_t p = 0; p < points; ++p) {
        uint32_t cp = codepoints[p];
        if (cp <= 0xFFFF) {
            out[utf16++] = (WCHAR)cp;
        } else {
            cp -= 0x10000;
            out[utf16++] = (WCHAR)(0xD800 + (cp >> 10));
            out[utf16++] = (WCHAR)(0xDC00 + (cp & 0x3FF));
        }
    }
    out[utf16] = 0;
    *output = out;
    *output_length = utf16;
    {
        WCHAR *roundtrip = NULL;
        int roundtrip_length = 0;
        int has_deviation = 0;
        for (int d = 0; d < utf16; ++d) {
            if (out[d] == 0x00DF || out[d] == 0x03C2 || out[d] == 0x1E9E) {
                has_deviation = 1;
                break;
            }
        }
        int check = has_deviation
            ? punycode_encode_nontransitional(
                out, utf16, &roundtrip, &roundtrip_length
            )
            : normaliz_convert(0, out, utf16, &roundtrip, &roundtrip_length);
        if ((has_deviation && check != 1) || (!has_deviation && check != KORAL_IDNA_OK)) {
            free(out);
            *output = NULL;
            *output_length = 0;
            return KORAL_IDNA_INVALID_PUNYCODE;
        }
        if (roundtrip_length != length) {
            free(roundtrip);
            free(out);
            *output = NULL;
            *output_length = 0;
            return KORAL_IDNA_INVALID_PUNYCODE;
        }
        for (int r = 0; r < length; ++r) {
            WCHAR expected = input[r];
            WCHAR actual = roundtrip[r];
            if (expected >= L'A' && expected <= L'Z') expected += L'a' - L'A';
            if (expected != actual) {
                free(roundtrip);
                free(out);
                *output = NULL;
                *output_length = 0;
                return KORAL_IDNA_INVALID_PUNYCODE;
            }
        }
        free(roundtrip);
    }
    return KORAL_IDNA_OK;
}

static int convert_nontransitional_unicode(
    const WCHAR *input,
    int length,
    WCHAR **output,
    int *output_length
) {
    WCHAR *parts = NULL;
    size_t capacity = (size_t)length + 64;
    size_t used = 0;
    int start = 0;
    for (int index = 0; index <= length; ++index) {
        int is_end = index == length;
        WCHAR separator = is_end ? 0 : input[index];
        if (!is_end && separator != L'.' && separator != 0x3002
                && separator != 0xFF0E && separator != 0xFF61) {
            continue;
        }
        if (is_end && start == length) break;
        WCHAR *unicode = NULL;
        int unicode_length = 0;
        int result;
        int label_length = index - start;
        if (label_length >= 4 && input[start] == L'x' && input[start + 1] == L'n'
                && input[start + 2] == L'-' && input[start + 3] == L'-') {
            result = punycode_decode_label(
                input + start, label_length, &unicode, &unicode_length
            );
        } else {
            result = normaliz_convert(
                1, input + start, label_length, &unicode, &unicode_length
            );
        }
        if (result != KORAL_IDNA_OK) return result;
        if (!parts) {
            parts = (WCHAR *)malloc(capacity * sizeof(WCHAR));
            if (!parts) {
                free(unicode);
                return KORAL_IDNA_BACKEND_FAILURE;
            }
        }
        if (used + (size_t)unicode_length + 2 > capacity) {
            capacity = (used + (size_t)unicode_length + 64) * 2;
            WCHAR *grown = (WCHAR *)realloc(parts, capacity * sizeof(WCHAR));
            if (!grown) {
                free(parts);
                free(unicode);
                return KORAL_IDNA_BACKEND_FAILURE;
            }
            parts = grown;
        }
        memcpy(parts + used, unicode, (size_t)unicode_length * sizeof(WCHAR));
        used += (size_t)unicode_length;
        free(unicode);
        if (!is_end) parts[used++] = L'.';
        start = index + 1;
    }
    parts[used] = 0;
    *output = parts;
    *output_length = (int)used;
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
    if (input_length == 0) {
        return KORAL_IDNA_EMPTY_LABEL;
    }
    wide = utf8_to_wide(input, input_length, &wide_length);
    if (wide == NULL) {
        return GetLastError() == ERROR_NOT_ENOUGH_MEMORY
            ? KORAL_IDNA_BACKEND_FAILURE
            : KORAL_IDNA_INVALID_CODE_POINT;
    }

    result = validate_source_idna(wide, wide_length);
    if (result != KORAL_IDNA_OK) {
        free(wide);
        return result;
    }

    if (!to_unicode) {
        result = convert_nontransitional_ascii(
            wide, wide_length, &ascii, &ascii_length
        );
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
        int index;
        for (index = 0; index < ascii_length; ++index) {
            if (ascii[index] >= L'A' && ascii[index] <= L'Z') {
                ascii[index] += L'a' - L'A';
            }
        }
        converted = ascii;
        converted_length = ascii_length;
    } else {
        result = convert_nontransitional_unicode(
            wide, wide_length, &converted, &converted_length
        );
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
