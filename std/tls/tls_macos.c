#include <Security/Security.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

typedef struct koral_tls_buffer {
    uint8_t *data;
    size_t length;
    size_t capacity;
    size_t offset;
} koral_tls_buffer;

typedef struct koral_tls_session {
    SSLContextRef context;
    koral_tls_buffer input;
    koral_tls_buffer output;
    CFMutableArrayRef roots;
    CFMutableArrayRef alpn;
    CFMutableArrayRef identity_chain;
    CFArrayRef cached_peer_chain;
    char *cache_peer_id;
    char *cache_server_name;
    uint64_t cache_id;
    uint64_t config_hash;
    int server;
    int client_auth_mode;
    int client_system_roots;
    int saw_peer_auth;
    int resumed;
    int certificate_installed;
    int alpn_installed;
    int error_kind;
    char error_detail[256];
    int configured;
    int closed;
} koral_tls_session;

void __koral_tls_session_free(koral_tls_session *session);
int __koral_tls_session_peer_count(koral_tls_session *session);

static _Thread_local char koral_tls_global_error[256];
static void *core_symbol(const char *name);
static void hash_bytes(koral_tls_session *session, const uint8_t *bytes, size_t length) {
    if (!session->config_hash) {
        session->config_hash = UINT64_C(1469598103934665603);
    }
    for (size_t index = 0; index < length; ++index) {
        session->config_hash ^= bytes[index];
        session->config_hash *= UINT64_C(1099511628211);
    }
}

static void *security_symbol(const char *name) {
    static _Atomic(void *) handle;
    void *observed = atomic_load_explicit(&handle, memory_order_acquire);
    if (!observed) {
        void *opened = dlopen(
            "/System/Library/Frameworks/Security.framework/Security",
            RTLD_NOW | RTLD_LOCAL
        );
        if (opened &&
            !atomic_compare_exchange_strong_explicit(
                &handle,
                &observed,
                opened,
                memory_order_release,
                memory_order_acquire
            )) {
            dlclose(opened);
        } else {
            observed = opened;
        }
    }
    void *symbol = observed ? dlsym(observed, name) : NULL;
    if (!symbol) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "TLS backend could not load %s",
            name
        );
    }
    return symbol;
}

static void *core_symbol(const char *name) {
    static _Atomic(void *) handle;
    void *observed = atomic_load_explicit(&handle, memory_order_acquire);
    if (!observed) {
        void *opened = dlopen(
            "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",
            RTLD_NOW | RTLD_LOCAL
        );
        if (opened &&
            !atomic_compare_exchange_strong_explicit(
                &handle,
                &observed,
                opened,
                memory_order_release,
                memory_order_acquire
            )) {
            dlclose(opened);
        } else {
            observed = opened;
        }
    }
    void *symbol = observed ? dlsym(observed, name) : NULL;
    if (!symbol) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "TLS backend could not load %s",
            name
        );
    }
    return symbol;
}

#define SECURITY(type, name) ((type)security_symbol(#name))
#define CORE(type, name) ((type)core_symbol(#name))

static void set_error(koral_tls_session *session, int kind, OSStatus status) {
    if (!session) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "SecureTransport OSStatus %d",
            (int)status
        );
        return;
    }
    session->error_kind = kind;
    snprintf(
        session->error_detail,
        sizeof(session->error_detail),
        "SecureTransport OSStatus %d",
        (int)status
    );
}

static int base64_value(unsigned char value) {
    if (value >= 'A' && value <= 'Z') return value - 'A';
    if (value >= 'a' && value <= 'z') return value - 'a' + 26;
    if (value >= '0' && value <= '9') return value - '0' + 52;
    if (value == '+') return 62;
    if (value == '/') return 63;
    return -1;
}

static int der_element(
    const uint8_t *bytes,
    size_t length,
    size_t *offset,
    uint8_t expected_tag,
    const uint8_t **content,
    size_t *content_length
) {
    if (*offset >= length || bytes[(*offset)++] != expected_tag) return 0;
    if (*offset >= length) return 0;
    size_t count = bytes[(*offset)++];
    if (count & 0x80) {
        size_t octets = count & 0x7f;
        if (octets == 0 || octets > sizeof(size_t) || *offset + octets > length) return 0;
        count = 0;
        while (octets-- > 0) {
            count = count << 8 | bytes[(*offset)++];
        }
    }
    if (count > length - *offset) return 0;
    *content = bytes + *offset;
    *content_length = count;
    *offset += count;
    return 1;
}

static int normalize_private_key_der(
    const uint8_t *bytes,
    size_t length,
    int encoding,
    uint8_t **der,
    size_t *der_length
) {
    if (encoding == 0) {
        *der = (uint8_t *)malloc(length ? length : 1);
        if (!*der) return 0;
        memcpy(*der, bytes, length);
        *der_length = length;
        return 1;
    }
    const uint8_t *start = memchr(bytes, '\n', length);
    const uint8_t *end = NULL;
    if (!start || ++start >= bytes + length ||
        !(end = (const uint8_t *)strstr((const char *)start, "\n-----END"))) return 0;
    size_t capacity = (size_t)(end - start) * 3 / 4 + 3;
    *der = (uint8_t *)malloc(capacity);
    if (!*der) return 0;
    size_t output = 0;
    unsigned accumulator = 0;
    int bits = 0;
    for (const uint8_t *cursor = start; cursor < end; ++cursor) {
        if (*cursor == '\r' || *cursor == '\n') continue;
        if (*cursor == '=') break;
        int value = base64_value(*cursor);
        if (value < 0) {
            free(*der);
            *der = NULL;
            return 0;
        }
        accumulator = accumulator << 6 | (unsigned)value;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            (*der)[output++] = (uint8_t)(accumulator >> bits);
        }
    }
    *der_length = output;
    return output != 0;
}

static int extract_pkcs8_private_value(
    const uint8_t *der,
    size_t length,
    const uint8_t **inner,
    size_t *inner_length
) {
    size_t offset = 0;
    const uint8_t *sequence = NULL;
    size_t sequence_length = 0;
    if (!der_element(der, length, &offset, 0x30, &sequence, &sequence_length)) return 0;
    size_t inner_offset = 0;
    const uint8_t *ignored = NULL;
    size_t ignored_length = 0;
    if (!der_element(sequence, sequence_length, &inner_offset, 0x02,
            &ignored, &ignored_length) ||
        !der_element(sequence, sequence_length, &inner_offset, 0x30,
            &ignored, &ignored_length)) {
        return 0;
    }
    return der_element(
        sequence, sequence_length, &inner_offset, 0x04, inner, inner_length);
}

static SecKeyRef import_private_key(
        const uint8_t *bytes,
        size_t length,
        koral_tls_session *error_session,
        CFDataRef *canonical
    ) {
        typedef OSStatus (*SecItemImportFn)(
            CFDataRef, CFStringRef, SecExternalFormat *, SecExternalItemType *,
            SecItemImportExportFlags, const SecItemImportExportKeyParameters *,
            SecKeychainRef, CFArrayRef *
        );
        typedef OSStatus (*SecItemExportFn)(
            CFTypeRef, SecExternalFormat, SecItemImportExportFlags,
            const SecItemImportExportKeyParameters *, CFDataRef *
        );
        typedef CFDataRef (*CFDataCreateFn)(CFAllocatorRef, const UInt8 *, CFIndex);
        typedef CFIndex (*CFArrayGetCountFn)(CFArrayRef);
        typedef const void *(*CFArrayGetValueAtIndexFn)(CFArrayRef, CFIndex);
        typedef void (*CFRetainFn)(CFTypeRef);
        typedef void (*CFReleaseFn)(CFTypeRef);
        SecItemImportFn item_import = SECURITY(SecItemImportFn, SecItemImport);
        SecItemExportFn item_export = SECURITY(SecItemExportFn, SecItemExport);
        CFDataCreateFn data_create = CORE(CFDataCreateFn, CFDataCreate);
        CFArrayGetCountFn array_count = CORE(CFArrayGetCountFn, CFArrayGetCount);
        CFArrayGetValueAtIndexFn array_value =
            CORE(CFArrayGetValueAtIndexFn, CFArrayGetValueAtIndex);
        CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
        CFRetainFn retain = (CFRetainFn)core_symbol("CFRetain");
        if (!item_import || !item_export || !data_create || !array_count ||
            !array_value || !retain || !release) {
            set_error(error_session, 6, errSecNotAvailable);
            return NULL;
        }
        const uint8_t *private_key = bytes;
        size_t private_key_length = length;
        uint8_t *normalized = NULL;
        size_t normalized_length = 0;
        if (!normalize_private_key_der(
                bytes, length,
                length >= 5 && memcmp(bytes, "-----", 5) == 0 ? 1 : 0,
                &normalized, &normalized_length
            )) {
            set_error(error_session, 1, errSecDecode);
            return NULL;
        }
        const uint8_t *inner = NULL;
        size_t inner_length = 0;
        if (extract_pkcs8_private_value(
                normalized, normalized_length, &inner, &inner_length
            )) {
            private_key = inner;
            private_key_length = inner_length;
        } else {
            private_key = normalized;
            private_key_length = normalized_length;
        }
        CFDataRef encoded = data_create(
            NULL, private_key, (CFIndex)private_key_length);
        CFArrayRef imported = NULL;
        SecExternalFormat format = kSecFormatOpenSSL;
        SecExternalItemType item_type = kSecItemTypeUnknown;
        OSStatus status = encoded
            ? item_import(
                  encoded, NULL, &format, &item_type,
                  0, NULL, NULL, &imported
              )
            : errSecAllocate;
        if (status != errSecSuccess || !imported || array_count(imported) == 0) {
            set_error(error_session, 1, status);
            if (imported) release(imported);
            if (encoded) release(encoded);
            free(normalized);
            return NULL;
        }
        SecKeyRef key = (SecKeyRef)array_value(imported, 0);
        if (!key || (item_type != kSecItemTypePrivateKey &&
                     item_type != kSecItemTypeUnknown)) {
            set_error(error_session, 1, errSecDecode);
            release(imported);
            if (encoded) release(encoded);
            free(normalized);
            return NULL;
        }
        retain(key);
        if (canonical) {
            *canonical = NULL;
            status = item_export(
                key, kSecFormatOpenSSL, 0, NULL, canonical
            );
            if (status != errSecSuccess || !*canonical) {
                set_error(error_session, 1, status);
                release(key);
                release(imported);
                release(encoded);
                return NULL;
            }
        }
        release(imported);
        if (encoded) release(encoded);
        free(normalized);
        return key;
}

static int buffer_append(koral_tls_buffer *buffer, const void *data, size_t length) {
    if (length == 0) {
        return 1;
    }
    size_t remaining = buffer->capacity - buffer->length;
    if (remaining < length) {
        size_t required = buffer->length + length;
        size_t capacity = buffer->capacity ? buffer->capacity : 4096;
        while (capacity < required) {
            if (capacity > SIZE_MAX / 2) {
                return 0;
            }
            capacity *= 2;
        }
        uint8_t *replacement = realloc(buffer->data, capacity);
        if (!replacement) {
            return 0;
        }
        buffer->data = replacement;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->length, data, length);
    buffer->length += length;
    return 1;
}

static OSStatus tls_read_callback(
    SSLConnectionRef connection,
    void *data,
    size_t *data_length
) {
    koral_tls_session *session = (koral_tls_session *)connection;
    size_t available = session->input.length - session->input.offset;
    if (available == 0) {
        *data_length = 0;
        return errSSLWouldBlock;
    }
    size_t count = available < *data_length ? available : *data_length;
    memcpy(data, session->input.data + session->input.offset, count);
    session->input.offset += count;
    *data_length = count;
    if (session->input.offset == session->input.length) {
        session->input.offset = 0;
        session->input.length = 0;
    }
    return errSecSuccess;
}

static OSStatus tls_write_callback(
    SSLConnectionRef connection,
    const void *data,
    size_t *data_length
) {
    koral_tls_session *session = (koral_tls_session *)connection;
    if (!buffer_append(&session->output, data, *data_length)) {
        *data_length = 0;
        return errSSLClosedAbort;
    }
    return errSecSuccess;
}

static int copy_data_out(CFDataRef data, uint8_t *out, size_t out_capacity, size_t *out_length) {
    CFIndex (*get_length)(CFDataRef) = CORE(CFIndex (*)(CFDataRef), CFDataGetLength);
    const UInt8 *(*get_bytes)(CFDataRef) = CORE(const UInt8 *(*)(CFDataRef), CFDataGetBytePtr);
    if (!get_length || !get_bytes) {
        return -1;
    }
    CFIndex length = get_length(data);
    if ((size_t)length > out_capacity) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "certificate output buffer too small"
        );
        return -1;
    }
    const UInt8 *bytes = get_bytes(data);
    if (length > 0 && !bytes) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "certificate data is unavailable"
        );
        return -1;
    }
    if (length > 0) {
        memcpy(out, bytes, (size_t)length);
    }
    *out_length = (size_t)length;
    return 0;
}

int __koral_tls_certificate_to_der(
    const uint8_t *bytes,
    size_t length,
    int32_t encoding,
    uint8_t *out,
    size_t out_capacity,
    size_t *out_length
) {
    typedef CFDataRef (*CFDataCreateFn)(CFAllocatorRef, const UInt8 *, CFIndex);
    typedef SecCertificateRef (*SecCertificateCreateWithDataFn)(CFAllocatorRef, CFDataRef);
    typedef CFDataRef (*SecCertificateCopyDataFn)(SecCertificateRef);
    typedef OSStatus (*SecItemImportFn)(
        CFDataRef,
        CFStringRef,
        SecExternalFormat *,
        SecExternalItemType *,
        SecItemImportExportFlags,
        const SecItemImportExportKeyParameters *,
        SecKeychainRef,
        CFArrayRef *
    );
    typedef CFIndex (*CFArrayGetCountFn)(CFArrayRef);
    typedef const void *(*CFArrayGetValueAtIndexFn)(CFArrayRef, CFIndex);
    typedef void (*CFReleaseFn)(CFTypeRef);

    void *release_symbol = core_symbol("CFRelease");
    CFDataCreateFn data_create = CORE(CFDataCreateFn, CFDataCreate);
    SecCertificateCreateWithDataFn cert_create =
        SECURITY(SecCertificateCreateWithDataFn, SecCertificateCreateWithData);
    SecCertificateCopyDataFn cert_copy = SECURITY(SecCertificateCopyDataFn, SecCertificateCopyData);
    SecItemImportFn item_import = SECURITY(SecItemImportFn, SecItemImport);
    CFArrayGetCountFn array_count = CORE(CFArrayGetCountFn, CFArrayGetCount);
    CFArrayGetValueAtIndexFn array_value =
        CORE(CFArrayGetValueAtIndexFn, CFArrayGetValueAtIndex);
    CFReleaseFn release = (CFReleaseFn)release_symbol;
    if (!data_create || !cert_create || !cert_copy || !item_import ||
        !array_count || !array_value || !release) {
        return -1;
    }

    CFDataRef encoded = data_create(NULL, bytes, (CFIndex)length);
    if (!encoded) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error), "out of memory");
        return -1;
    }
    SecCertificateRef certificate = NULL;
    int is_pem = encoding == 1 && length >= 5 && memcmp(bytes, "-----", 5) == 0;
    if ((encoding != 0 && encoding != 1) || (encoding == 1 && !is_pem)) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error), "expected PEM certificate");
        return -1;
    }
    if (is_pem) {
        SecExternalFormat format = kSecFormatUnknown;
        SecExternalItemType item_type = kSecItemTypeUnknown;
        CFArrayRef imported = NULL;
        OSStatus status = item_import(
            encoded,
            NULL,
            &format,
            &item_type,
            0,
            NULL,
            NULL,
            &imported
        );
        if (status != errSecSuccess || !imported || array_count(imported) != 1) {
            snprintf(
                koral_tls_global_error,
                sizeof(koral_tls_global_error),
                "Security.framework rejected certificate PEM (OSStatus %d)",
                (int)status
            );
            if (imported) {
                release(imported);
            }
            release(encoded);
            return -1;
        }
        certificate = (SecCertificateRef)array_value(imported, 0);
        CFDataRef canonical = cert_copy(certificate);
        int result = copy_data_out(canonical, out, out_capacity, out_length);
        if (canonical) {
            release(canonical);
        }
        release(imported);
        release(encoded);
        return result;
    }

    certificate = cert_create(NULL, encoded);
    if (!certificate) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "Security.framework rejected certificate DER"
        );
        release(encoded);
        return -1;
    }
    CFDataRef canonical = cert_copy(certificate);
    int result = copy_data_out(canonical, out, out_capacity, out_length);
    if (canonical) {
        release(canonical);
    }
    release(certificate);
    release(encoded);
    return result;
}

int __koral_tls_private_key_to_der(
    const uint8_t *bytes,
    size_t length,
    int32_t encoding,
    uint8_t *out,
    size_t out_capacity,
    size_t *out_length
) {
    if ((encoding != 0 && encoding != 1) ||
        (encoding == 1 && (length < 5 || memcmp(bytes, "-----", 5) != 0))) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "expected unencrypted PEM or DER private key"
        );
        return -1;
    }
    uint8_t *canonical_bytes = NULL;
    size_t canonical_length = 0;
    if (!normalize_private_key_der(
            bytes, length, encoding, &canonical_bytes, &canonical_length
        )) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error),
            "Security.framework rejected private-key encoding");
        return -1;
    }
    const uint8_t *inner = NULL;
    size_t inner_length = 0;
    if (!extract_pkcs8_private_value(
            canonical_bytes, canonical_length, &inner, &inner_length
        )) {
        free(canonical_bytes);
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error),
            "Security.framework rejected private-key structure");
        return -1;
    }
    SecKeyRef key = import_private_key(canonical_bytes, canonical_length, NULL, NULL);
    typedef void (*CFReleaseFn)(CFTypeRef);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    if (!key || !release || canonical_length > out_capacity) {
        *out_length = canonical_length;
        free(canonical_bytes);
        if (key && release) release(key);
        return -1;
    }
    memcpy(out, canonical_bytes, canonical_length);
    *out_length = canonical_length;
    free(canonical_bytes);
    release(key);
    return 0;
}

int __koral_tls_private_key_pem_to_der_with_password(
    const uint8_t *bytes,
    size_t length,
    const uint8_t *password,
    size_t password_length,
    uint8_t *out,
    size_t out_capacity,
    size_t *out_length
) {
    typedef CFDataRef (*CFDataCreateFn)(CFAllocatorRef, const UInt8 *, CFIndex);
    typedef CFStringRef (*CFStringCreateWithBytesFn)(
        CFAllocatorRef, const UInt8 *, CFIndex, CFStringEncoding, Boolean
    );
    typedef OSStatus (*SecItemImportFn)(
        CFDataRef, CFStringRef, SecExternalFormat *, SecExternalItemType *,
        SecItemImportExportFlags, const SecItemImportExportKeyParameters *,
        SecKeychainRef, CFArrayRef *
    );
    typedef CFIndex (*CFArrayGetCountFn)(CFArrayRef);
    typedef const void *(*CFArrayGetValueAtIndexFn)(CFArrayRef, CFIndex);
    typedef CFDataRef (*SecKeyCopyExternalRepresentationFn)(SecKeyRef, CFErrorRef *);
    typedef void (*CFReleaseFn)(CFTypeRef);
    CFDataCreateFn data_create = CORE(CFDataCreateFn, CFDataCreate);
    CFStringCreateWithBytesFn string_create =
        CORE(CFStringCreateWithBytesFn, CFStringCreateWithBytes);
    SecItemImportFn item_import = SECURITY(SecItemImportFn, SecItemImport);
    CFArrayGetCountFn array_count = CORE(CFArrayGetCountFn, CFArrayGetCount);
    CFArrayGetValueAtIndexFn array_value =
        CORE(CFArrayGetValueAtIndexFn, CFArrayGetValueAtIndex);
    SecKeyCopyExternalRepresentationFn copy_external =
        SECURITY(SecKeyCopyExternalRepresentationFn, SecKeyCopyExternalRepresentation);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    if (!data_create || !string_create || !item_import || !array_count ||
        !array_value || !copy_external || !release) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error),
            "password-protected private keys are unsupported");
        return -2;
    }
    CFDataRef encoded = data_create(NULL, bytes, (CFIndex)length);
    CFStringRef passphrase = string_create(
        NULL, password, (CFIndex)password_length, kCFStringEncodingUTF8, false
    );
    CFArrayRef imported = NULL;
    SecExternalFormat format = kSecFormatOpenSSL;
    static const uint8_t encrypted_pkcs8_marker[] =
        "-----BEGIN ENCRYPTED PRIVATE KEY-----";
    static const uint8_t encrypted_openssl_marker[] =
        "Proc-Type: 4,ENCRYPTED";
    if (length >= sizeof(encrypted_pkcs8_marker) - 1 &&
        memcmp(
            bytes,
            encrypted_pkcs8_marker,
            sizeof(encrypted_pkcs8_marker) - 1
        ) == 0) {
        format = kSecFormatWrappedPKCS8;
    } else {
        size_t marker_length = sizeof(encrypted_openssl_marker) - 1;
        for (size_t index = 0; index + marker_length <= length; ++index) {
            if (memcmp(
                    bytes + index,
                    encrypted_openssl_marker,
                    marker_length
                ) == 0) {
                format = kSecFormatWrappedOpenSSL;
                break;
            }
        }
    }
    SecExternalItemType item_type = kSecItemTypePrivateKey;
    SecItemImportExportKeyParameters parameters;
    memset(&parameters, 0, sizeof(parameters));
    parameters.version = SEC_KEY_IMPORT_EXPORT_PARAMS_VERSION;
    parameters.passphrase = passphrase;
    OSStatus status = encoded && passphrase
        ? item_import(
              encoded, NULL, &format, &item_type, 0,
              &parameters, NULL, &imported
          )
        : errSecParam;
    SecKeyRef key = status == errSecSuccess && imported &&
        array_count(imported) == 1
        ? (SecKeyRef)array_value(imported, 0)
        : NULL;
    CFErrorRef error = NULL;
    CFDataRef external = key ? copy_external(key, &error) : NULL;
    int result = -1;
    if (external) {
        result = copy_data_out(external, out, out_capacity, out_length);
    } else if (key) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error),
            "password-protected private-key export is unsupported (OSStatus %d)",
            (int)status);
        result = -2;
    } else {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error),
            "Security.framework rejected password-protected private key (OSStatus %d)",
            (int)status);
    }
    if (external) release(external);
    if (error) release(error);
    if (imported) release(imported);
    if (passphrase) release(passphrase);
    if (encoded) release(encoded);
    return result;
}

uint64_t __koral_tls_session_cache_new(void) {
    snprintf(
        koral_tls_global_error,
        sizeof(koral_tls_global_error),
        "SecureTransport does not expose a bounded controllable session cache"
    );
    return 0;
}

int __koral_tls_session_cache_count(uint64_t cache_id) {
    (void)cache_id;
    return -1;
}

int __koral_tls_session_cache_clear(uint64_t cache_id) {
    (void)cache_id;
    return -1;
}

int __koral_tls_session_cache_free(uint64_t cache_id) {
    (void)cache_id;
    return 0;
}

int __koral_tls_last_global_error(char *out, size_t capacity) {
    size_t length = strnlen(koral_tls_global_error, sizeof(koral_tls_global_error) - 1);
    size_t count = length < capacity ? length : capacity;
    if (count > 0) {
        memcpy(out, koral_tls_global_error, count);
    }
    return (int)count;
}

static koral_tls_session *new_tls_session(
    int server,
    const uint8_t *server_name,
    size_t server_name_length
) {
    typedef SSLContextRef (*SSLCreateContextFn)(CFAllocatorRef, SSLProtocolSide, SSLConnectionType);
    typedef OSStatus (*SSLSetIOFuncsFn)(SSLContextRef, SSLReadFunc, SSLWriteFunc);
    typedef OSStatus (*SSLSetPeerDomainNameFn)(SSLContextRef, const void *, size_t);
    typedef OSStatus (*SSLSetProtocolVersionMinFn)(SSLContextRef, SSLProtocol);
    SSLCreateContextFn create_context =
        SECURITY(SSLCreateContextFn, SSLCreateContext);
    SSLSetIOFuncsFn set_io = SECURITY(SSLSetIOFuncsFn, SSLSetIOFuncs);
    SSLSetPeerDomainNameFn set_peer = SECURITY(SSLSetPeerDomainNameFn, SSLSetPeerDomainName);
    if (!create_context || !set_io || !set_peer) {
        return NULL;
    }
    koral_tls_session *session = calloc(1, sizeof(*session));
    if (!session) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error), "out of memory");
        return NULL;
    }
    session->server = server;
    session->context = create_context(
        NULL, server ? kSSLServerSide : kSSLClientSide, kSSLStreamType);
    if (!session->context) {
        free(session);
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "SecureTransport could not create TLS context"
        );
        return NULL;
    }
    OSStatus status = set_io(session->context, tls_read_callback, tls_write_callback);
    if (status == errSecSuccess) {
        SSLSetProtocolVersionMinFn set_min =
            SECURITY(
                SSLSetProtocolVersionMinFn,
                SSLSetProtocolVersionMin
            );
        status = set_min
            ? set_min(session->context, kTLSProtocol12)
            : errSecNotAvailable;
    }
    if (status == errSecSuccess) {
        typedef OSStatus (*SSLSetConnectionFn)(SSLContextRef, SSLConnectionRef);
        SSLSetConnectionFn set_connection =
            SECURITY(SSLSetConnectionFn, SSLSetConnection);
        status = set_connection
            ? set_connection(session->context, session)
            : errSecNotAvailable;
    }
    if (status == errSecSuccess && !server) {
        status = set_peer(session->context, server_name, server_name_length);
    }
    if (status != errSecSuccess) {
        typedef OSStatus (*SSLDisposeContextFn)(SSLContextRef);
        SSLDisposeContextFn dispose = SECURITY(SSLDisposeContextFn, SSLDisposeContext);
        if (dispose) {
            dispose(session->context);
        }
        free(session);
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "SecureTransport setup failed (OSStatus %d)",
            (int)status
        );
        return NULL;
    }
    typedef CFMutableArrayRef (*CFArrayCreateMutableFn)(
        CFAllocatorRef,
        CFIndex,
        const CFArrayCallBacks *
    );
    CFArrayCreateMutableFn array_create = CORE(CFArrayCreateMutableFn, CFArrayCreateMutable);
    const CFArrayCallBacks *callbacks =
        CORE(const CFArrayCallBacks *, kCFTypeArrayCallBacks);
    if (array_create && callbacks) {
        session->roots = array_create(NULL, 0, callbacks);
        session->alpn = array_create(NULL, 0, callbacks);
        session->identity_chain = array_create(NULL, 0, callbacks);
    }
    return session;
}

koral_tls_session *__koral_tls_session_new(
    const uint8_t *server_name,
    size_t server_name_length,
    uint64_t cache_id,
    size_t cache_capacity
) {
    (void)cache_capacity;
    koral_tls_session *session = new_tls_session(0, server_name, server_name_length);
    if (!session) return NULL;
    if (cache_id != 0) {
        session->cache_server_name = malloc(server_name_length + 1);
        if (!session->cache_server_name) {
            __koral_tls_session_free(session);
            return NULL;
        }
        memcpy(session->cache_server_name, server_name, server_name_length);
        session->cache_server_name[server_name_length] = '\0';
        session->cache_id = cache_id;
    }
    return session;
}

koral_tls_session *__koral_tls_server_session_new(void) {
    return new_tls_session(1, NULL, 0);
}

int __koral_tls_session_add_root(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    typedef CFDataRef (*CFDataCreateFn)(CFAllocatorRef, const UInt8 *, CFIndex);
    typedef SecCertificateRef (*SecCertificateCreateWithDataFn)(CFAllocatorRef, CFDataRef);
    typedef void (*CFReleaseFn)(CFTypeRef);
    typedef void (*CFArrayAppendValueFn)(CFMutableArrayRef, const void *);
    CFDataCreateFn data_create = CORE(CFDataCreateFn, CFDataCreate);
    SecCertificateCreateWithDataFn cert_create =
        SECURITY(SecCertificateCreateWithDataFn, SecCertificateCreateWithData);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    CFArrayAppendValueFn append = CORE(CFArrayAppendValueFn, CFArrayAppendValue);
    if (!session || !session->roots || !data_create || !cert_create || !release || !append) {
        set_error(session, 6, errSecNotAvailable);
        return -1;
    }
    CFDataRef data = data_create(NULL, bytes, (CFIndex)length);
    SecCertificateRef certificate = data ? cert_create(NULL, data) : NULL;
    if (data) {
        release(data);
    }
    if (!certificate) {
        set_error(session, 2, errSecDecode);
        return -1;
    }
    append(session->roots, certificate);
    hash_bytes(session, bytes, length);
    release(certificate);
    return 0;
}

int __koral_tls_session_add_alpn(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    typedef CFStringRef (*CFStringCreateWithBytesFn)(
        CFAllocatorRef,
        const UInt8 *,
        CFIndex,
        CFStringEncoding,
        Boolean
    );
    typedef void (*CFReleaseFn)(CFTypeRef);
    typedef void (*CFArrayAppendValueFn)(CFMutableArrayRef, const void *);
    CFStringCreateWithBytesFn string_create =
        CORE(CFStringCreateWithBytesFn, CFStringCreateWithBytes);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    CFArrayAppendValueFn append = CORE(CFArrayAppendValueFn, CFArrayAppendValue);
    if (!session || !session->alpn || !string_create || !release || !append) {
        set_error(session, 6, errSecNotAvailable);
        return -1;
    }
    CFStringRef protocol = string_create(NULL, bytes, (CFIndex)length, kCFStringEncodingASCII, false);
    if (!protocol) {
        set_error(session, 4, errSecParam);
        return -1;
    }
    append(session->alpn, protocol);
    hash_bytes(session, bytes, length);
    release(protocol);
    return 0;
}

int __koral_tls_session_set_identity(
    koral_tls_session *session,
    const uint8_t *certificate_bytes,
    size_t certificate_length,
    const uint8_t *key_bytes,
    size_t key_length
) {
    typedef CFDataRef (*CFDataCreateFn)(CFAllocatorRef, const UInt8 *, CFIndex);
    typedef SecCertificateRef (*SecCertificateCreateWithDataFn)(CFAllocatorRef, CFDataRef);
    typedef SecIdentityRef (*SecIdentityCreateFn)(CFAllocatorRef, SecCertificateRef, SecKeyRef);
    typedef void (*CFArrayAppendValueFn)(CFMutableArrayRef, const void *);
    typedef void (*CFReleaseFn)(CFTypeRef);
    CFDataCreateFn data_create = CORE(CFDataCreateFn, CFDataCreate);
    SecCertificateCreateWithDataFn cert_create =
        SECURITY(SecCertificateCreateWithDataFn, SecCertificateCreateWithData);
    SecIdentityCreateFn identity_create =
        SECURITY(SecIdentityCreateFn, SecIdentityCreate);
    CFArrayAppendValueFn append = CORE(CFArrayAppendValueFn, CFArrayAppendValue);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    if (!session || !session->identity_chain || !data_create || !cert_create ||
        !identity_create || !append || !release) {
        set_error(session, 6, errSecNotAvailable);
        return -1;
    }

    CFDataRef certificate_data = data_create(
        NULL, certificate_bytes, (CFIndex)certificate_length);
    SecCertificateRef certificate =
        certificate_data ? cert_create(NULL, certificate_data) : NULL;
    SecKeyRef key = import_private_key(key_bytes, key_length, session, NULL);
    SecIdentityRef identity =
        certificate && key ? identity_create(NULL, certificate, key) : NULL;
    if (!certificate_data || !certificate || !key || !identity) {
        set_error(session, 1, errSecDecode);
        if (identity) release(identity);
        if (certificate) release(certificate);
        if (certificate_data) release(certificate_data);
        if (key) release(key);
        return -1;
    }
    append(session->identity_chain, identity);
    hash_bytes(session, certificate_bytes, certificate_length);
    hash_bytes(session, key_bytes, key_length);
    release(identity);
    release(certificate);
    release(certificate_data);
    release(key);
    return 0;
}

int __koral_tls_identity_validate(
    const uint8_t *certificate_bytes,
    size_t certificate_length,
    const uint8_t *key_bytes,
    size_t key_length
) {
    typedef CFDataRef (*CFDataCreateFn)(CFAllocatorRef, const UInt8 *, CFIndex);
    typedef SecCertificateRef (*SecCertificateCreateWithDataFn)(CFAllocatorRef, CFDataRef);
    typedef SecKeyRef (*SecCertificateCopyKeyFn)(SecCertificateRef);
    typedef SecKeyRef (*SecKeyCopyPublicKeyFn)(SecKeyRef);
    typedef CFDataRef (*SecKeyCopyExternalRepresentationFn)(SecKeyRef, CFErrorRef *);
    typedef Boolean (*CFEqualFn)(CFTypeRef, CFTypeRef);
    typedef void (*CFReleaseFn)(CFTypeRef);
    CFDataCreateFn data_create = CORE(CFDataCreateFn, CFDataCreate);
    SecCertificateCreateWithDataFn create_cert =
        SECURITY(SecCertificateCreateWithDataFn, SecCertificateCreateWithData);
    SecCertificateCopyKeyFn copy_cert_key =
        SECURITY(SecCertificateCopyKeyFn, SecCertificateCopyKey);
    SecKeyCopyPublicKeyFn copy_public =
        SECURITY(SecKeyCopyPublicKeyFn, SecKeyCopyPublicKey);
    SecKeyCopyExternalRepresentationFn copy_external =
        SECURITY(SecKeyCopyExternalRepresentationFn, SecKeyCopyExternalRepresentation);
    CFEqualFn equal = (CFEqualFn)core_symbol("CFEqual");
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    CFDataRef cert_data = data_create
        ? data_create(NULL, certificate_bytes, (CFIndex)certificate_length)
        : NULL;
    SecCertificateRef certificate = cert_data && create_cert
        ? create_cert(NULL, cert_data)
        : NULL;
    SecKeyRef private_key = import_private_key(key_bytes, key_length, NULL, NULL);
    SecKeyRef certificate_key = certificate && copy_cert_key
        ? copy_cert_key(certificate)
        : NULL;
    SecKeyRef private_public = private_key && copy_public
        ? copy_public(private_key)
        : NULL;
    CFErrorRef cert_error = NULL;
    CFErrorRef key_error = NULL;
    CFDataRef cert_public_data = certificate_key && copy_external
        ? copy_external(certificate_key, &cert_error)
        : NULL;
    CFDataRef key_public_data = private_public && copy_external
        ? copy_external(private_public, &key_error)
        : NULL;
    int matches = cert_public_data && key_public_data && equal &&
        equal(cert_public_data, key_public_data);
    if (!matches) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error),
            "TLS certificate and private key do not match");
    }
    if (cert_public_data && release) release(cert_public_data);
    if (key_public_data && release) release(key_public_data);
    if (cert_error && release) release(cert_error);
    if (key_error && release) release(key_error);
    if (certificate_key && release) release(certificate_key);
    if (private_public && release) release(private_public);
    if (private_key && release) release(private_key);
    if (certificate && release) release(certificate);
    if (cert_data && release) release(cert_data);
    return matches ? 0 : -1;
}

int __koral_tls_session_add_identity_chain_certificate(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    typedef CFDataRef (*CFDataCreateFn)(CFAllocatorRef, const UInt8 *, CFIndex);
    typedef SecCertificateRef (*SecCertificateCreateWithDataFn)(CFAllocatorRef, CFDataRef);
    typedef void (*CFArrayAppendValueFn)(CFMutableArrayRef, const void *);
    typedef void (*CFReleaseFn)(CFTypeRef);
    CFDataCreateFn data_create = CORE(CFDataCreateFn, CFDataCreate);
    SecCertificateCreateWithDataFn cert_create =
        SECURITY(SecCertificateCreateWithDataFn, SecCertificateCreateWithData);
    CFArrayAppendValueFn append = CORE(CFArrayAppendValueFn, CFArrayAppendValue);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    if (!session || !session->identity_chain || !data_create || !cert_create ||
        !append || !release) {
        set_error(session, 6, errSecNotAvailable);
        return -1;
    }
    CFDataRef data = data_create(NULL, bytes, (CFIndex)length);
    SecCertificateRef certificate = data ? cert_create(NULL, data) : NULL;
    if (!certificate) {
        if (data) release(data);
        set_error(session, 1, errSecDecode);
        return -1;
    }
    append(session->identity_chain, certificate);
    hash_bytes(session, bytes, length);
    release(certificate);
    release(data);
    return 0;
}

int __koral_tls_session_set_client_auth(
    koral_tls_session *session,
    int32_t mode,
    int32_t system_roots
) {
    if (!session || !session->server || mode < 0 || mode > 2) return -1;
    session->client_auth_mode = mode;
    session->client_system_roots = system_roots;
    return 0;
}

int __koral_tls_session_set_server_tickets(
    koral_tls_session *session,
    int32_t enabled
) {
    typedef OSStatus (*SSLSetSessionTicketsEnabledFn)(SSLContextRef, Boolean);
    SSLSetSessionTicketsEnabledFn set_tickets =
        SECURITY(SSLSetSessionTicketsEnabledFn, SSLSetSessionTicketsEnabled);
    if (!session || !session->server || !set_tickets) return -1;
    OSStatus status = set_tickets(session->context, enabled != 0);
    if (status != errSecSuccess) {
        set_error(session, 6, status);
        return -1;
    }
    return 0;
}

static OSStatus apply_session_config(koral_tls_session *session) {
    typedef OSStatus (*SSLSetALPNProtocolsFn)(SSLContextRef, CFArrayRef);
    typedef OSStatus (*SSLSetSessionOptionFn)(SSLContextRef, SSLSessionOption, Boolean);
    typedef OSStatus (*SSLSetCertificateFn)(SSLContextRef, CFArrayRef);
    typedef OSStatus (*SSLSetClientSideAuthenticateFn)(SSLContextRef, SSLAuthenticate);
    typedef OSStatus (*SSLSetCertificateAuthoritiesFn)(SSLContextRef, CFTypeRef, Boolean);
    typedef CFIndex (*CFArrayGetCountFn)(CFArrayRef);
    CFArrayGetCountFn array_count = CORE(CFArrayGetCountFn, CFArrayGetCount);
    if (!array_count) {
        return errSecNotAvailable;
    }
    if (session->configured) {
        return errSecSuccess;
    }
    OSStatus status = errSecSuccess;
    if (status == errSecSuccess && session->cache_id) {
        size_t name_length = strlen(session->cache_server_name);
        size_t key_length = name_length + 40;
        session->cache_peer_id = malloc(key_length);
        if (!session->cache_peer_id) return errSecAllocate;
        int prefix = snprintf(
            session->cache_peer_id,
            key_length,
            "%016llx:%016llx:",
            (unsigned long long)session->cache_id,
            (unsigned long long)session->config_hash
        );
        memcpy(session->cache_peer_id + prefix, session->cache_server_name, name_length);
        typedef OSStatus (*SSLSetPeerIDFn)(SSLContextRef, const void *, size_t);
        SSLSetPeerIDFn set_id = SECURITY(SSLSetPeerIDFn, SSLSetPeerID);
        if (!set_id) return errSecNotAvailable;
        status = set_id(
            session->context, session->cache_peer_id, (size_t)prefix + name_length);
    }
    if (!session->server) {
        SSLSetSessionOptionFn set_option =
            SECURITY(SSLSetSessionOptionFn, SSLSetSessionOption);
        status = set_option
            ? set_option(
                  session->context,
                  kSSLSessionOptionBreakOnServerAuth,
                  true
              )
            : errSecNotAvailable;
    }
    if (status == errSecSuccess && array_count(session->identity_chain) > 0) {
        SSLSetCertificateFn set_certificate =
            SECURITY(SSLSetCertificateFn, SSLSetCertificate);
        status = set_certificate
            ? set_certificate(session->context, session->identity_chain)
            : errSecNotAvailable;
        if (status == errSecSuccess) {
            session->certificate_installed = 1;
        }
    }
    if (status == errSecSuccess && session->server && session->client_auth_mode > 0) {
        SSLSetSessionOptionFn set_option =
            SECURITY(SSLSetSessionOptionFn, SSLSetSessionOption);
        status = set_option
            ? set_option(
                  session->context,
                  kSSLSessionOptionBreakOnClientAuth,
                  true
              )
            : errSecNotAvailable;
        if (status != errSecSuccess) return status;
        SSLSetClientSideAuthenticateFn set_auth =
            SECURITY(SSLSetClientSideAuthenticateFn, SSLSetClientSideAuthenticate);
        status = set_auth
            ? set_auth(
                  session->context,
                  session->client_auth_mode == 2
                      ? kAlwaysAuthenticate : kTryAuthenticate
              )
            : errSecNotAvailable;
        if (status == errSecSuccess && array_count(session->roots) > 0) {
            SSLSetCertificateAuthoritiesFn set_authorities =
                SECURITY(SSLSetCertificateAuthoritiesFn, SSLSetCertificateAuthorities);
            status = set_authorities
                ? set_authorities(session->context, session->roots, true)
                : errSecNotAvailable;
        }
    }
    if (status == errSecSuccess && array_count(session->alpn) > 0) {
        SSLSetALPNProtocolsFn set_alpn =
            SECURITY(SSLSetALPNProtocolsFn, SSLSetALPNProtocols);
        status = set_alpn ? set_alpn(session->context, session->alpn) : errSecNotAvailable;
        if (status == errSecSuccess) {
            session->alpn_installed = 1;
        }
    }
    if (status == errSecSuccess) {
        session->configured = 1;
    }
    return status;
}

int __koral_tls_session_handshake(koral_tls_session *session) {
    typedef OSStatus (*SSLHandshakeFn)(SSLContextRef);
    static const int TLS_ERROR_HANDSHAKE = 0;
    static const int TLS_ERROR_CERTIFICATE = 1;
    SSLHandshakeFn handshake = SECURITY(SSLHandshakeFn, SSLHandshake);
    if (!session || !handshake) {
        set_error(session, 6, errSecNotAvailable);
        return -1;
    }
    OSStatus status = apply_session_config(session);
    if (status != errSecSuccess) {
        set_error(session, TLS_ERROR_HANDSHAKE, status);
        return -1;
    }
    status = handshake(session->context);
    if (status == errSSLServerAuthCompleted) {
        session->saw_peer_auth = 1;
        typedef OSStatus (*SSLCopyPeerTrustFn)(SSLContextRef, SecTrustRef *);
        typedef OSStatus (*SecTrustSetAnchorCertificatesFn)(SecTrustRef, CFArrayRef);
        typedef OSStatus (*SecTrustSetAnchorCertificatesOnlyFn)(SecTrustRef, Boolean);
        typedef Boolean (*SecTrustEvaluateWithErrorFn)(SecTrustRef, CFErrorRef *);
        typedef OSStatus (*SecTrustEvaluateFn)(SecTrustRef, SecTrustResultType *);
        typedef void (*CFReleaseFn)(CFTypeRef);
        typedef CFIndex (*CFErrorGetCodeFn)(CFErrorRef);
        SSLCopyPeerTrustFn copy_trust =
            SECURITY(SSLCopyPeerTrustFn, SSLCopyPeerTrust);
        SecTrustSetAnchorCertificatesFn set_anchors =
            SECURITY(SecTrustSetAnchorCertificatesFn, SecTrustSetAnchorCertificates);
        SecTrustSetAnchorCertificatesOnlyFn anchors_only =
            SECURITY(SecTrustSetAnchorCertificatesOnlyFn, SecTrustSetAnchorCertificatesOnly);
        SecTrustEvaluateWithErrorFn evaluate_with_error =
            SECURITY(SecTrustEvaluateWithErrorFn, SecTrustEvaluateWithError);
        SecTrustEvaluateFn evaluate = SECURITY(SecTrustEvaluateFn, SecTrustEvaluate);
        CFErrorGetCodeFn error_code = CORE(CFErrorGetCodeFn, CFErrorGetCode);
        CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
        SecTrustRef trust = NULL;
        SecTrustResultType result = kSecTrustResultInvalid;
        OSStatus trust_status = copy_trust ? copy_trust(session->context, &trust) : errSecNotAvailable;
        int manual_error_kind = TLS_ERROR_CERTIFICATE;
        if (trust_status == errSecSuccess && trust && set_anchors && anchors_only &&
            (evaluate_with_error || evaluate)) {
            trust_status = set_anchors(trust, session->roots);
            if (trust_status == errSecSuccess) {
                trust_status = anchors_only(
                    trust,
                    session->server && !session->client_system_roots
                );
            }
            if (trust_status == errSecSuccess && evaluate_with_error) {
                CFErrorRef trust_error = NULL;
                if (evaluate_with_error(trust, &trust_error)) {
                    result = kSecTrustResultProceed;
                } else {
                    if (error_code && trust_error &&
                        error_code(trust_error) == errSSLHostNameMismatch) {
                        manual_error_kind = 2;
                    }
                    trust_status = errSSLXCertChainInvalid;
                }
                if (trust_error && release) {
                    release(trust_error);
                }
            } else if (trust_status == errSecSuccess && evaluate) {
                trust_status = evaluate(trust, &result);
            }
        }
        CFArrayRef verified_chain = NULL;
        if (trust && trust_status == errSecSuccess) {
            typedef CFArrayRef (*SecTrustCopyCertificateChainFn)(SecTrustRef);
            SecTrustCopyCertificateChainFn copy_chain =
                SECURITY(
                    SecTrustCopyCertificateChainFn,
                    SecTrustCopyCertificateChain
                );
            verified_chain = copy_chain ? copy_chain(trust) : NULL;
        }
        if (trust && release) {
            release(trust);
        }
        if (trust_status != errSecSuccess) {
            if (verified_chain && release) release(verified_chain);
            set_error(session, manual_error_kind, trust_status);
            return -1;
        }
        if (result != kSecTrustResultProceed &&
            result != kSecTrustResultUnspecified) {
            session->error_kind = TLS_ERROR_CERTIFICATE;
            snprintf(
                session->error_detail,
                sizeof(session->error_detail),
                "SecTrust certificate evaluation failed with result %d",
                (int)result
            );
            if (verified_chain && release) release(verified_chain);
            return -1;
        }
        if (session->server && verified_chain) {
            if (session->cached_peer_chain) {
                release(session->cached_peer_chain);
            }
            session->cached_peer_chain = verified_chain;
            verified_chain = NULL;
        }
        if (verified_chain && release) {
            release(verified_chain);
        }
        status = handshake(session->context);
    }
    if (status == errSecSuccess) {
        if (session->cache_peer_id) {
            session->resumed = !session->saw_peer_auth;
        }
        if (session->server && session->client_auth_mode > 0) {
            int peer_count = __koral_tls_session_peer_count(session);
            if (session->client_auth_mode == 2 && peer_count == 0) {
                session->error_kind = TLS_ERROR_CERTIFICATE;
                snprintf(session->error_detail, sizeof(session->error_detail),
                    "server requires a TLS client certificate");
                return -1;
            }
            if (peer_count < 0 && session->client_auth_mode == 2) return -1;
        }
        return 1;
    }
    if (status == errSSLWouldBlock) {
        return 0;
    }
    int kind = TLS_ERROR_HANDSHAKE;
    switch (status) {
        case errSSLBadCert:
        case errSSLXCertChainInvalid:
        case errSSLPeerCertExpired:
        case errSSLPeerCertRevoked:
        case errSSLNoRootCert:
        case errSSLPeerCertUnknown:
        case errSSLHostNameMismatch:
            kind = status == errSSLHostNameMismatch ? 2 : TLS_ERROR_CERTIFICATE;
            break;
        default:
            break;
    }
    set_error(session, kind, status);
    return -1;
}

int __koral_tls_session_input(koral_tls_session *session, const uint8_t *bytes, size_t length) {
    return session && buffer_append(&session->input, bytes, length) ? 0 : -1;
}

int __koral_tls_session_output(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    if (!session) {
        return -1;
    }
    size_t available = session->output.length;
    size_t count = available < capacity ? available : capacity;
    if (count > 0) {
        memcpy(out, session->output.data, count);
        memmove(
            session->output.data,
            session->output.data + count,
            available - count
        );
        session->output.length -= count;
    }
    *out_length = count;
    return 0;
}

int __koral_tls_session_read(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    typedef OSStatus (*SSLReadFn)(SSLContextRef, void *, size_t, size_t *);
    SSLReadFn read = SECURITY(SSLReadFn, SSLRead);
    if (!session || !read) {
        set_error(session, 6, errSecNotAvailable);
        return -1;
    }
    size_t processed = 0;
    OSStatus status = read(session->context, out, capacity, &processed);
    *out_length = processed;
    if (status == errSecSuccess) {
        return processed > 0 ? 1 : 2;
    }
    if (status == errSSLWouldBlock) {
        return processed > 0 ? 1 : 0;
    }
    if (status == errSSLClosedGraceful) {
        return 2;
    }
    set_error(session, 3, status);
    return -1;
}

int __koral_tls_session_write(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length,
    size_t *out_length
) {
    typedef OSStatus (*SSLWriteFn)(SSLContextRef, const void *, size_t, size_t *);
    SSLWriteFn write = SECURITY(SSLWriteFn, SSLWrite);
    if (!session || !write) {
        set_error(session, 6, errSecNotAvailable);
        return -1;
    }
    size_t processed = 0;
    OSStatus status = write(session->context, bytes, length, &processed);
    *out_length = processed;
    if (status == errSecSuccess) {
        return processed > 0 ? 1 : 0;
    }
    if (status == errSSLWouldBlock) {
        return processed > 0 ? 1 : 0;
    }
    set_error(session, 3, status);
    return -1;
}

int __koral_tls_session_close_notify(koral_tls_session *session) {
    typedef OSStatus (*SSLCloseFn)(SSLContextRef);
    SSLCloseFn close_notify = SECURITY(SSLCloseFn, SSLClose);
    if (!session || !close_notify) {
        set_error(session, 6, errSecNotAvailable);
        return -1;
    }
    if (session->closed) {
        return 1;
    }
    OSStatus status = close_notify(session->context);
    if (status == errSecSuccess) {
        session->closed = 1;
        return 1;
    }
    if (status == errSSLWouldBlock) {
        return 0;
    }
    set_error(session, 3, status);
    return -1;
}

int __koral_tls_session_alpn(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    typedef OSStatus (*SSLCopyALPNProtocolsFn)(SSLContextRef, CFArrayRef *);
    typedef CFIndex (*CFArrayGetCountFn)(CFArrayRef);
    typedef const void *(*CFArrayGetValueAtIndexFn)(CFArrayRef, CFIndex);
    typedef Boolean (*CFStringGetCStringFn)(CFStringRef, char *, CFIndex, CFStringEncoding);
    typedef void (*CFReleaseFn)(CFTypeRef);
    SSLCopyALPNProtocolsFn copy_alpn =
        SECURITY(SSLCopyALPNProtocolsFn, SSLCopyALPNProtocols);
    CFArrayGetCountFn array_count = CORE(CFArrayGetCountFn, CFArrayGetCount);
    CFArrayGetValueAtIndexFn array_value =
        CORE(CFArrayGetValueAtIndexFn, CFArrayGetValueAtIndex);
    CFStringGetCStringFn get_cstring = CORE(CFStringGetCStringFn, CFStringGetCString);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    *out_length = 0;
    if (!session || !copy_alpn || !array_count || !array_value || !get_cstring || !release) {
        if (session) {
            set_error(session, 6, errSecNotAvailable);
        }
        return -1;
    }
    CFArrayRef protocols = NULL;
    OSStatus status = copy_alpn(session->context, &protocols);
    int owns_protocols = status == errSecSuccess;
    if (status == errSecParam) {
        if (protocols) {
            release(protocols);
        }
        if (array_count(session->alpn) != 1) {
            return 0;
        }
        protocols = session->alpn;
    }
    if (status == errSecSuccess &&
        (!protocols || array_count(protocols) == 0) &&
        array_count(session->alpn) == 1) {
        if (protocols) release(protocols);
        protocols = session->alpn;
        owns_protocols = 0;
    }
    if ((status != errSecSuccess && status != errSecParam) ||
        !protocols || array_count(protocols) == 0) {
        if (protocols) {
            if (owns_protocols) {
                release(protocols);
            }
        }
        if (status != errSecSuccess) {
            set_error(session, 3, status);
            return -1;
        }
        return 0;
    }
    char text[256];
    CFStringRef selected = (CFStringRef)array_value(protocols, 0);
    if (get_cstring(selected, text, (CFIndex)sizeof(text), kCFStringEncodingUTF8)) {
        size_t length = strnlen(text, sizeof(text));
        if (length > capacity) {
            if (owns_protocols) release(protocols);
            set_error(session, 3, errSecBufferTooSmall);
            return -1;
        }
        memcpy(out, text, length);
        *out_length = length;
    } else {
        if (owns_protocols) release(protocols);
        set_error(session, 3, errSecDecode);
        return -1;
    }
    release(protocols);
    return 0;
}

static int peer_certificates(koral_tls_session *session, CFArrayRef *out) {
    typedef OSStatus (*SSLCopyPeerTrustFn)(SSLContextRef, SecTrustRef *);
    typedef OSStatus (*SSLCopyPeerCertificatesFn)(SSLContextRef, CFArrayRef *);
    typedef CFArrayRef (*SecTrustCopyCertificateChainFn)(SecTrustRef);
    typedef CFIndex (*CFArrayGetCountFn)(CFArrayRef);
    typedef void (*CFReleaseFn)(CFTypeRef);
    SSLCopyPeerTrustFn copy_trust = SECURITY(SSLCopyPeerTrustFn, SSLCopyPeerTrust);
    SSLCopyPeerCertificatesFn copy_peer =
        SECURITY(SSLCopyPeerCertificatesFn, SSLCopyPeerCertificates);
    SecTrustCopyCertificateChainFn copy_chain =
        SECURITY(SecTrustCopyCertificateChainFn, SecTrustCopyCertificateChain);
    CFArrayGetCountFn count = CORE(CFArrayGetCountFn, CFArrayGetCount);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    if (!session || !copy_trust || !copy_chain || !copy_peer || !count || !release) {
        if (session) {
            set_error(session, 6, errSecNotAvailable);
        }
        return -1;
    }
    if (session->cached_peer_chain) {
        typedef CFArrayRef (*CFArrayCreateCopyFn)(CFAllocatorRef, CFArrayRef);
        CFArrayCreateCopyFn copy = CORE(CFArrayCreateCopyFn, CFArrayCreateCopy);
        *out = copy ? copy(NULL, session->cached_peer_chain) : NULL;
        return *out ? 0 : -1;
    }
    SecTrustRef trust = NULL;
    OSStatus status = copy_trust(session->context, &trust);
    if (status != errSecSuccess || !trust) {
        set_error(session, 1, status);
        return -1;
    }
    *out = copy_chain(trust);
    release(trust);
    if ((!*out || count(*out) == 0) && session->server) {
        if (*out) release(*out);
        *out = NULL;
        if (copy_peer(session->context, out) != errSecSuccess) *out = NULL;
    }
    if (!*out) {
        set_error(session, 1, errSecNoTrustSettings);
        return -1;
    }
    return 0;
}

int __koral_tls_session_peer_count(koral_tls_session *session) {
    typedef CFIndex (*CFArrayGetCountFn)(CFArrayRef);
    typedef void (*CFReleaseFn)(CFTypeRef);
    typedef OSStatus (*SSLGetClientCertificateStateFn)(
        SSLContextRef, SSLClientCertificateState *
    );
    if (session && session->cached_peer_chain) {
        CFArrayGetCountFn count = CORE(CFArrayGetCountFn, CFArrayGetCount);
        CFIndex length = count ? count(session->cached_peer_chain) : -1;
        return length >= 0 && length <= INT_MAX ? (int)length : -1;
    }
    if (session && session->server) {
        SSLGetClientCertificateStateFn get_state =
            SECURITY(
                SSLGetClientCertificateStateFn,
                SSLGetClientCertificateState
            );
        SSLClientCertificateState state = kSSLClientCertNone;
        if (get_state && get_state(session->context, &state) == errSecSuccess &&
            state == kSSLClientCertNone) {
            return 0;
        }
    }
    CFArrayRef certificates = NULL;
    if (peer_certificates(session, &certificates) != 0) {
        return -1;
    }
    CFArrayGetCountFn count = CORE(CFArrayGetCountFn, CFArrayGetCount);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    int result = -1;
    if (count && release) {
        CFIndex length = count(certificates);
        if (length >= 0 && length <= INT_MAX) {
            result = (int)length;
        } else {
            set_error(session, 1, errSecNoTrustSettings);
        }
    } else if (session) {
        set_error(session, 6, errSecNotAvailable);
    }
    if (release) {
        release(certificates);
    }
    return result;
}

int __koral_tls_session_reused(koral_tls_session *session) {
    return session ? session->resumed : 0;
}

int __koral_tls_session_peer_der(
    koral_tls_session *session,
    int index,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    typedef CFIndex (*CFArrayGetCountFn)(CFArrayRef);
    typedef const void *(*CFArrayGetValueAtIndexFn)(CFArrayRef, CFIndex);
    typedef CFDataRef (*SecCertificateCopyDataFn)(SecCertificateRef);
    typedef void (*CFReleaseFn)(CFTypeRef);
    CFArrayRef certificates = NULL;
    if (peer_certificates(session, &certificates) != 0) {
        return -1;
    }
    CFArrayGetCountFn count = CORE(CFArrayGetCountFn, CFArrayGetCount);
    CFArrayGetValueAtIndexFn value = CORE(CFArrayGetValueAtIndexFn, CFArrayGetValueAtIndex);
    SecCertificateCopyDataFn copy = SECURITY(SecCertificateCopyDataFn, SecCertificateCopyData);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    if (!count || !value || !copy || !release || index < 0 || index >= count(certificates)) {
        if (release) {
            release(certificates);
        }
        set_error(session, 1, errSecParam);
        return -1;
    }
    SecCertificateRef certificate = (SecCertificateRef)value(certificates, index);
    CFDataRef data = copy(certificate);
    int result = data ? copy_data_out(data, out, capacity, out_length) : -1;
    if (result != 0) {
        set_error(session, 1, errSecDecode);
    }
    if (data) {
        release(data);
    }
    release(certificates);
    return result;
}

int __koral_tls_session_error_kind(koral_tls_session *session) {
    return session ? session->error_kind : 6;
}

int __koral_tls_session_error_detail(koral_tls_session *session, char *out, size_t capacity) {
    if (!session) {
        return __koral_tls_last_global_error(out, capacity);
    }
    size_t length = strnlen(session->error_detail, sizeof(session->error_detail) - 1);
    size_t count = length < capacity ? length : capacity;
    if (count > 0) {
        memcpy(out, session->error_detail, count);
    }
    return (int)count;
}

void __koral_tls_session_free(koral_tls_session *session) {
    if (!session) {
        return;
    }
    typedef void (*CFReleaseFn)(CFTypeRef);
    typedef OSStatus (*SSLDisposeContextFn)(SSLContextRef);
    SSLDisposeContextFn dispose = SECURITY(SSLDisposeContextFn, SSLDisposeContext);
    CFReleaseFn release = (CFReleaseFn)core_symbol("CFRelease");
    if (dispose) {
        dispose(session->context);
    }
    if (release) {
        if (session->roots) {
            release(session->roots);
        }
        if (session->alpn && !session->alpn_installed) {
            release(session->alpn);
        }
        if (session->identity_chain && !session->certificate_installed) {
            release(session->identity_chain);
        }
        if (session->cached_peer_chain) {
            release(session->cached_peer_chain);
        }
    }
    free(session->input.data);
    free(session->output.data);
    free(session->cache_peer_id);
    free(session->cache_server_name);
    free(session);
}
