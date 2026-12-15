#define SECURITY_WIN32
#define SCHANNEL_USE_BLACKLISTS

#include <windows.h>
#include <wincrypt.h>
#include <winternl.h>
#include <schannel.h>
#include <security.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _MSC_VER
#pragma comment(lib, "Crypt32.lib")
#pragma comment(lib, "Secur32.lib")
#endif

typedef struct koral_tls_buffer {
    uint8_t *data;
    size_t length;
    size_t capacity;
} koral_tls_buffer;

typedef struct koral_tls_certificate {
    uint8_t *data;
    size_t length;
} koral_tls_certificate;

typedef struct koral_tls_session {
    WCHAR *server_name;
    HCERTSTORE roots;
    UNICODE_STRING *alpn;
    WCHAR **alpn_storage;
    uint8_t *alpn_wire;
    size_t alpn_length;
    DWORD alpn_count;
    DWORD alpn_capacity;
    CredHandle credentials;
    CtxtHandle context;
    int credentials_valid;
    int context_valid;
    int established;
    int configured;
    int renegotiating;
    int closing;
    int closed;
    int server;
    int client_auth_mode;
    int system_roots;
    int session_reused;
    uint8_t selected_alpn[255];
    size_t selected_alpn_length;
    HCERTSTORE identity_store;
    PCCERT_CONTEXT identity_certificate;
    HCRYPTPROV legacy_key_provider;
    WCHAR legacy_key_container[96];
    NCRYPT_PROV_HANDLE key_provider;
    NCRYPT_KEY_HANDLE private_key_handle;
    uint64_t cache_id;
    koral_tls_buffer input;
    koral_tls_buffer output;
    koral_tls_buffer plaintext;
    koral_tls_buffer renegotiation_input;
    koral_tls_certificate *peer_certificates;
    DWORD peer_certificate_count;
    DWORD custom_root_count;
    int error_kind;
    char error_detail[512];
} koral_tls_session;

#ifdef _MSC_VER
static __declspec(thread) char koral_tls_global_error[512];
#else
static __thread char koral_tls_global_error[512];
#endif
static volatile LONG koral_tls_key_counter = 0;

enum {
    TLS_ERROR_HANDSHAKE = 0,
    TLS_ERROR_CERTIFICATE = 1,
    TLS_ERROR_HOST_MISMATCH = 2,
    TLS_ERROR_PROTOCOL = 3,
    TLS_ERROR_IO = 4,
    TLS_ERROR_TIMED_OUT = 5,
    TLS_ERROR_UNSUPPORTED = 6,
    TLS_ERROR_OTHER = 7
};

static size_t bounded_string_length(const char *text, size_t capacity) {
    size_t length = 0;
    while (length < capacity && text[length] != '\0') {
        ++length;
    }
    return length;
}

static int append_error(char *buffer, size_t capacity, const char *prefix, DWORD error) {
    char message[384] = "";
    DWORD flags = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD length = FormatMessageA(
        flags,
        NULL,
        error,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        message,
        (DWORD)sizeof(message),
        NULL
    );
    while (length > 0 && (message[length - 1] == '\r' || message[length - 1] == '\n')) {
        --length;
    }
    message[length < sizeof(message) ? length : sizeof(message) - 1] = '\0';
    if (message[0] != '\0') {
        return snprintf(
            buffer,
            capacity,
            "%s (0x%08lx: %s)",
            prefix,
            (unsigned long)error,
            message
        );
    }
    return snprintf(buffer, capacity, "%s (0x%08lx)", prefix, (unsigned long)error);
}

static void set_error(
    koral_tls_session *session,
    int kind,
    const char *prefix,
    DWORD error
) {
    if (session) {
        session->error_kind = kind;
        append_error(session->error_detail, sizeof(session->error_detail), prefix, error);
    } else {
        append_error(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            prefix,
            error
        );
    }
}

static void set_text_error(koral_tls_session *session, int kind, const char *text) {
    char *destination = session ? session->error_detail : koral_tls_global_error;
    size_t capacity = session ? sizeof(session->error_detail) :
                                sizeof(koral_tls_global_error);
    if (session) {
        session->error_kind = kind;
    }
    snprintf(destination, capacity, "%s", text);
}

static int buffer_reserve(koral_tls_buffer *buffer, size_t extra) {
    if (extra > SIZE_MAX - buffer->length) {
        return 0;
    }
    size_t required = buffer->length + extra;
    if (required <= buffer->capacity) {
        return 1;
    }
    size_t capacity = buffer->capacity ? buffer->capacity : 4096;
    while (capacity < required) {
        if (capacity > SIZE_MAX / 2) {
            capacity = required;
            break;
        }
        capacity *= 2;
    }
    uint8_t *replacement = (uint8_t *)realloc(buffer->data, capacity);
    if (!replacement) {
        return 0;
    }
    buffer->data = replacement;
    buffer->capacity = capacity;
    return 1;
}

static int buffer_append(koral_tls_buffer *buffer, const void *data, size_t length) {
    if (length == 0) {
        return 1;
    }
    if (!data || !buffer_reserve(buffer, length)) {
        return 0;
    }
    memcpy(buffer->data + buffer->length, data, length);
    buffer->length += length;
    return 1;
}

static void buffer_consume(koral_tls_buffer *buffer, size_t length) {
    if (length >= buffer->length) {
        buffer->length = 0;
        return;
    }
    if (length != 0) {
        memmove(buffer->data, buffer->data + length, buffer->length - length);
        buffer->length -= length;
    }
}

static void buffer_release(koral_tls_buffer *buffer) {
    free(buffer->data);
    buffer->data = NULL;
    buffer->length = 0;
    buffer->capacity = 0;
}

static int valid_abi_output(size_t *length, uint8_t *out, size_t capacity) {
    if (!length) {
        return 0;
    }
    *length = 0;
    return capacity == 0 || out != NULL;
}

static WCHAR *utf8_to_wide(
    const uint8_t *bytes,
    size_t length,
    koral_tls_session *session
) {
    if (!bytes || length == 0 || length > INT_MAX) {
        set_text_error(session, TLS_ERROR_OTHER, "TLS server name must contain 1..2^31-1 bytes");
        return NULL;
    }
    if (memchr(bytes, 0, length) != NULL) {
        set_text_error(session, TLS_ERROR_OTHER, "TLS server name contains an embedded NUL");
        return NULL;
    }
    int wide_length = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        (const char *)bytes,
        (int)length,
        NULL,
        0
    );
    if (wide_length <= 0) {
        set_error(
            session,
            TLS_ERROR_OTHER,
            "TLS server name is not valid UTF-8",
            GetLastError()
        );
        return NULL;
    }
    if ((size_t)wide_length > SIZE_MAX / sizeof(WCHAR) - 1) {
        set_text_error(session, TLS_ERROR_OTHER, "TLS server name is too long");
        return NULL;
    }
    WCHAR *wide = (WCHAR *)malloc(((size_t)wide_length + 1) * sizeof(*wide));
    if (!wide) {
        set_text_error(session, TLS_ERROR_OTHER, "out of memory");
        return NULL;
    }
    if (MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            (const char *)bytes,
            (int)length,
            wide,
            wide_length
        ) != wide_length) {
        set_error(
            session,
            TLS_ERROR_OTHER,
            "Windows could not encode TLS server name",
            GetLastError()
        );
        free(wide);
        return NULL;
    }
    wide[wide_length] = L'\0';
    return wide;
}

int __koral_tls_certificate_to_der(
    const uint8_t *bytes,
    size_t length,
    int32_t encoding,
    uint8_t *out,
    size_t out_capacity,
    size_t *out_length
) {
    if (!valid_abi_output(out_length, out, out_capacity) ||
        (length != 0 && !bytes) ||
        length > UINT32_MAX) {
        set_text_error(NULL, TLS_ERROR_OTHER, "invalid certificate input");
        return -1;
    }
    PCCERT_CONTEXT context = NULL;
    if (encoding == 0) {
        context = CertCreateCertificateContext(
            X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
            bytes,
            (DWORD)length
        );
    }
    uint8_t *decoded = NULL;
    DWORD decoded_length = 0;
    if (!context && encoding == 1) {
        DWORD skipped = 0;
        DWORD flags = 0;
        if (!CryptStringToBinaryA(
                (const char *)bytes,
                (DWORD)length,
                CRYPT_STRING_BASE64HEADER,
                NULL,
                &decoded_length,
                &skipped,
                &flags
            )) {
            set_error(NULL, TLS_ERROR_CERTIFICATE, "Windows rejected certificate", GetLastError());
            return -1;
        }
        if (decoded_length == 0) {
            set_text_error(NULL, TLS_ERROR_CERTIFICATE, "certificate is empty");
            return -1;
        }
        decoded = (uint8_t *)malloc(decoded_length);
        if (!decoded) {
            set_text_error(NULL, TLS_ERROR_OTHER, "out of memory");
            return -1;
        }
        if (!CryptStringToBinaryA(
                (const char *)bytes,
                (DWORD)length,
                CRYPT_STRING_BASE64HEADER,
                decoded,
                &decoded_length,
                &skipped,
                &flags
            )) {
            set_error(NULL, TLS_ERROR_CERTIFICATE, "Windows rejected certificate PEM", GetLastError());
            free(decoded);
            return -1;
        }
        context = CertCreateCertificateContext(
            X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
            decoded,
            decoded_length
        );
        if (!context) {
            set_error(
                NULL,
                TLS_ERROR_CERTIFICATE,
                "decoded PEM does not contain an X.509 certificate",
                GetLastError()
            );
            free(decoded);
            return -1;
        }
    } else if (!context) {
        set_text_error(NULL, TLS_ERROR_CERTIFICATE, "expected DER certificate");
        return -1;
    }
    size_t required = (size_t)context->cbCertEncoded;
    if (required > out_capacity) {
        set_text_error(NULL, TLS_ERROR_OTHER, "certificate output buffer is too small");
        CertFreeCertificateContext(context);
        free(decoded);
        return -1;
    }
    if (required != 0) {
        memcpy(out, context->pbCertEncoded, required);
    }
    *out_length = required;
    CertFreeCertificateContext(context);
    free(decoded);
    return 0;
}

int __koral_tls_private_key_to_der(
    const uint8_t *bytes,
    size_t length,
    int32_t encoding,
    uint8_t *out,
    size_t out_capacity,
    size_t *out_length
) {
    if (!valid_abi_output(out_length, out, out_capacity) ||
        (length != 0 && !bytes) || length > UINT32_MAX) {
        set_text_error(NULL, TLS_ERROR_OTHER, "invalid private-key input");
        return -1;
    }
    uint8_t *decoded = NULL;
    DWORD decoded_length = (DWORD)length;
    const uint8_t *encoded = bytes;
    if (encoding == 1) {
        DWORD skipped = 0;
        DWORD flags = 0;
        if (!CryptStringToBinaryA(
                (const char *)bytes, (DWORD)length, CRYPT_STRING_BASE64HEADER,
                NULL, &decoded_length, &skipped, &flags
            )) {
            set_error(NULL, TLS_ERROR_CERTIFICATE,
                "Windows rejected private-key PEM", GetLastError());
            return -1;
        }
        decoded = (uint8_t *)malloc(decoded_length);
        if (!decoded || !CryptStringToBinaryA(
                (const char *)bytes, (DWORD)length, CRYPT_STRING_BASE64HEADER,
                decoded, &decoded_length, &skipped, &flags
            )) {
            free(decoded);
            set_error(NULL, TLS_ERROR_CERTIFICATE,
                "Windows rejected private-key PEM", GetLastError());
            return -1;
        }
        encoded = decoded;
    } else if (encoding != 0) {
        set_text_error(NULL, TLS_ERROR_CERTIFICATE, "expected DER private key");
        return -1;
    }
    DWORD parsed = 0;
    CRYPT_PRIVATE_KEY_INFO *info = NULL;
    BOOL valid = CryptDecodeObjectEx(
        X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
        PKCS_PRIVATE_KEY_INFO,
        encoded,
        decoded_length,
        CRYPT_DECODE_ALLOC_FLAG,
        NULL,
        &info,
        &parsed
    );
    if (!valid || !info) {
        set_error(NULL, TLS_ERROR_CERTIFICATE,
            "Windows rejected unencrypted PKCS#8 private key", GetLastError());
        free(decoded);
        return -1;
    }
    DWORD required = 0;
    if (!CryptEncodeObjectEx(
            X509_ASN_ENCODING, PKCS_PRIVATE_KEY_INFO, info, 0,
            NULL, NULL, &required
        ) || required > out_capacity) {
        *out_length = required;
        LocalFree(info);
        free(decoded);
        set_text_error(NULL, TLS_ERROR_OTHER, "private-key output buffer is too small");
        return -1;
    }
    DWORD produced = required;
    BOOL encoded_ok = CryptEncodeObjectEx(
        X509_ASN_ENCODING, PKCS_PRIVATE_KEY_INFO, info, 0,
        NULL, out, &produced
    );
    LocalFree(info);
    free(decoded);
    if (!encoded_ok) {
        set_error(NULL, TLS_ERROR_CERTIFICATE,
            "Windows could not canonicalize private key", GetLastError());
        return -1;
    }
    *out_length = produced;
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
    (void)bytes;
    (void)length;
    (void)password;
    (void)password_length;
    (void)out;
    (void)out_capacity;
    (void)out_length;
    DWORD decoded_length = 0;
    DWORD skipped = 0;
    DWORD flags = 0;
    if (length > UINT32_MAX ||
        !CryptStringToBinaryA(
            (const char *)bytes,
            (DWORD)length,
            CRYPT_STRING_BASE64HEADER,
            NULL,
            &decoded_length,
            &skipped,
            &flags
        )) {
        set_text_error(
            NULL,
            TLS_ERROR_CERTIFICATE,
            "Schannel rejected malformed password-protected PEM private key"
        );
        return -1;
    }
    set_text_error(
        NULL,
        TLS_ERROR_UNSUPPORTED,
        "Schannel cannot import password-protected PEM private keys"
    );
    return -2;
}

uint64_t __koral_tls_session_cache_new(void) {
    set_text_error(
        NULL,
        TLS_ERROR_UNSUPPORTED,
        "Schannel does not expose a bounded controllable session cache"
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
    size_t length = bounded_string_length(
        koral_tls_global_error,
        sizeof(koral_tls_global_error) - 1
    );
    size_t count = length < capacity ? length : capacity;
    if (count != 0 && out) {
        memcpy(out, koral_tls_global_error, count);
    }
    return (int)(out || count == 0 ? count : 0);
}

static void free_peer_certificates(koral_tls_session *session) {
    if (!session) {
        return;
    }
    for (DWORD index = 0; index < session->peer_certificate_count; ++index) {
        free(session->peer_certificates[index].data);
    }
    free(session->peer_certificates);
    session->peer_certificates = NULL;
    session->peer_certificate_count = 0;
}

static int save_peer_chain(koral_tls_session *session, PCCERT_CHAIN_CONTEXT chain) {
    if (!chain || chain->cChain == 0 || !chain->rgpChain[0]) {
        set_text_error(session, TLS_ERROR_CERTIFICATE, "Windows returned an empty peer chain");
        return 0;
    }
    PCERT_SIMPLE_CHAIN simple = chain->rgpChain[0];
    if (simple->cElement != 0 &&
        SIZE_MAX / simple->cElement < sizeof(koral_tls_certificate)) {
        set_text_error(session, TLS_ERROR_OTHER, "peer certificate chain is too large");
        return 0;
    }
    koral_tls_certificate *certificates = simple->cElement
        ? (koral_tls_certificate *)calloc(
              simple->cElement,
              sizeof(koral_tls_certificate)
          )
        : NULL;
    if (simple->cElement != 0 && !certificates) {
        set_text_error(session, TLS_ERROR_OTHER, "out of memory");
        return 0;
    }
    for (DWORD index = 0; index < simple->cElement; ++index) {
        PCCERT_CONTEXT context = simple->rgpElement[index]->pCertContext;
        size_t length = context ? (size_t)context->cbCertEncoded : 0;
        if (!context || length == 0 || !context->pbCertEncoded) {
            for (DWORD prior = 0; prior < index; ++prior) {
                free(certificates[prior].data);
            }
            free(certificates);
            set_text_error(
                session,
                TLS_ERROR_CERTIFICATE,
                "Windows returned an invalid peer certificate"
            );
            return 0;
        }
        certificates[index].data = (uint8_t *)malloc(length);
        if (!certificates[index].data) {
            for (DWORD prior = 0; prior < index; ++prior) {
                free(certificates[prior].data);
            }
            free(certificates);
            set_text_error(session, TLS_ERROR_OTHER, "out of memory");
            return 0;
        }
        memcpy(certificates[index].data, context->pbCertEncoded, length);
        certificates[index].length = length;
    }
    free_peer_certificates(session);
    session->peer_certificates = certificates;
    session->peer_certificate_count = simple->cElement;
    return 1;
}

static int chain_policy_status_kind(LONG error) {
    return (DWORD)error == (DWORD)CERT_E_CN_NO_MATCH
        ? TLS_ERROR_HOST_MISMATCH
        : TLS_ERROR_CERTIFICATE;
}

static int build_and_verify_chain(
    koral_tls_session *session,
    PCCERT_CONTEXT leaf,
    HCERTCHAINENGINE engine,
    PCCERT_CHAIN_CONTEXT *verified_chain,
    LONG *verification_error
) {
    PCCERT_CHAIN_CONTEXT chain = NULL;
    HCERTSTORE additional = leaf->hCertStore;
    LPSTR server_auth_usage = (LPSTR)szOID_PKIX_KP_SERVER_AUTH;
    CERT_CHAIN_PARA chain_parameters;
    memset(&chain_parameters, 0, sizeof(chain_parameters));
    chain_parameters.cbSize = sizeof(chain_parameters);
    chain_parameters.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
    chain_parameters.RequestedUsage.Usage.cUsageIdentifier = 1;
    chain_parameters.RequestedUsage.Usage.rgpszUsageIdentifier = &server_auth_usage;
    if (!CertGetCertificateChain(
            engine,
            leaf,
            NULL,
            additional,
            &chain_parameters,
            0,
            NULL,
            &chain
        )) {
        *verification_error = (LONG)HRESULT_FROM_WIN32(GetLastError());
        return 0;
    }
    CERT_CHAIN_POLICY_PARA policy_parameters;
    CERT_CHAIN_POLICY_STATUS policy_status;
    HTTPSPolicyCallbackData ssl_parameters;
    memset(&policy_parameters, 0, sizeof(policy_parameters));
    memset(&policy_status, 0, sizeof(policy_status));
    memset(&ssl_parameters, 0, sizeof(ssl_parameters));
    policy_parameters.cbSize = sizeof(policy_parameters);
    policy_parameters.pvExtraPolicyPara = &ssl_parameters;
    ssl_parameters.cbSize = sizeof(ssl_parameters);
    ssl_parameters.dwAuthType = session->server ? AUTHTYPE_CLIENT : AUTHTYPE_SERVER;
    ssl_parameters.pwszServerName = session->server ? NULL : session->server_name;
    policy_status.cbSize = sizeof(policy_status);
    if (CertVerifyCertificateChainPolicy(
            CERT_CHAIN_POLICY_SSL,
            chain,
            &policy_parameters,
            &policy_status
        ) && policy_status.dwError == 0) {
        *verified_chain = chain;
        *verification_error = 0;
        return 1;
    }
    if (policy_status.dwError != 0) {
        *verification_error = policy_status.dwError;
    } else {
        *verification_error = (LONG)HRESULT_FROM_WIN32(GetLastError());
    }
    CertFreeCertificateChain(chain);
    return 0;
}

static int verify_peer(koral_tls_session *session) {
    PCCERT_CONTEXT leaf = NULL;
    SECURITY_STATUS status = QueryContextAttributesW(
        &session->context,
        SECPKG_ATTR_REMOTE_CERT_CONTEXT,
        &leaf
    );
    if (status != SEC_E_OK || !leaf) {
        if (session->server && session->client_auth_mode == 1 &&
            status == SEC_E_NO_CREDENTIALS) {
            return 1;
        }
        set_error(
            session,
            TLS_ERROR_CERTIFICATE,
            "Schannel did not provide a peer certificate",
            (DWORD)status
        );
        return 0;
    }

    PCCERT_CHAIN_CONTEXT verified_chain = NULL;
    LONG verification_error = 0;
    int verified = session->server && !session->system_roots
        ? 0
        : build_and_verify_chain(
              session,
              leaf,
              NULL,
              &verified_chain,
              &verification_error
          );

    int system_policy_kind = chain_policy_status_kind(verification_error);
    if (!verified &&
        session->custom_root_count != 0 &&
        system_policy_kind != TLS_ERROR_HOST_MISMATCH) {
        CERT_CHAIN_ENGINE_CONFIG config;
        HCERTCHAINENGINE custom_engine = NULL;
        HCERTSTORE additional = leaf->hCertStore;
        memset(&config, 0, sizeof(config));
        config.cbSize = sizeof(config);
        config.hExclusiveRoot = session->roots;
        config.cAdditionalStore = additional ? 1 : 0;
        config.rghAdditionalStore = additional ? &additional : NULL;
        if (!CertCreateCertificateChainEngine(&config, &custom_engine)) {
            set_error(
                session,
                TLS_ERROR_CERTIFICATE,
                "Windows could not create the custom trust engine",
                GetLastError()
            );
            CertFreeCertificateContext(leaf);
            return 0;
        }
        verified = build_and_verify_chain(
            session,
            leaf,
            custom_engine,
            &verified_chain,
            &verification_error
        );
        CertFreeCertificateChainEngine(custom_engine);
    }

    if (!verified) {
        session->error_kind = system_policy_kind == TLS_ERROR_HOST_MISMATCH
            ? TLS_ERROR_HOST_MISMATCH
            : chain_policy_status_kind(verification_error);
        append_error(
            session->error_detail,
            sizeof(session->error_detail),
            session->error_kind == TLS_ERROR_HOST_MISMATCH
                ? "TLS peer hostname does not match the certificate"
                : "TLS peer certificate verification failed",
            (DWORD)verification_error
        );
        CertFreeCertificateContext(leaf);
        return 0;
    }

    int saved = save_peer_chain(session, verified_chain);
    CertFreeCertificateChain(verified_chain);
    CertFreeCertificateContext(leaf);
    return saved;
}

koral_tls_session *__koral_tls_session_new(
    const uint8_t *server_name,
    size_t server_name_length,
    uint64_t cache_id,
    size_t cache_capacity
) {
    (void)cache_capacity;
    koral_tls_session *session = (koral_tls_session *)calloc(1, sizeof(*session));
    if (!session) {
        set_text_error(NULL, TLS_ERROR_OTHER, "out of memory");
        return NULL;
    }
    session->cache_id = cache_id;
    session->server_name = utf8_to_wide(server_name, server_name_length, session);
    if (!session->server_name) {
        memcpy(
            koral_tls_global_error,
            session->error_detail,
            bounded_string_length(session->error_detail, sizeof(session->error_detail)) + 1
        );
        free(session);
        return NULL;
    }
    session->roots = CertOpenStore(
        CERT_STORE_PROV_MEMORY,
        0,
        (HCRYPTPROV_LEGACY)0,
        CERT_STORE_CREATE_NEW_FLAG,
        NULL
    );
    if (!session->roots) {
        set_error(NULL, TLS_ERROR_OTHER, "Windows could not create a custom root store", GetLastError());
        free(session->server_name);
        free(session);
        return NULL;
    }
    return session;
}

koral_tls_session *__koral_tls_server_session_new(void) {
    koral_tls_session *session = (koral_tls_session *)calloc(1, sizeof(*session));
    if (!session) {
        set_text_error(NULL, TLS_ERROR_OTHER, "out of memory");
        return NULL;
    }
    session->server = 1;
    session->roots = CertOpenStore(
        CERT_STORE_PROV_MEMORY, 0, (HCRYPTPROV_LEGACY)0,
        CERT_STORE_CREATE_NEW_FLAG, NULL
    );
    if (!session->roots) {
        set_error(NULL, TLS_ERROR_OTHER,
            "Windows could not create a custom client root store", GetLastError());
        free(session);
        return NULL;
    }
    return session;
}

static int acquire_credentials(koral_tls_session *session) {
    TLS_PARAMETERS parameters;
    SCH_CREDENTIALS credentials;
    memset(&parameters, 0, sizeof(parameters));
    memset(&credentials, 0, sizeof(credentials));
    parameters.cAlpnIds = session->server ? session->alpn_count : 0;
    parameters.rgstrAlpnIds =
        session->server && session->alpn_count ? session->alpn : NULL;
    parameters.grbitDisabledProtocols =
        (session->server
            ? (SP_PROT_SSL2_SERVER | SP_PROT_SSL3_SERVER |
               SP_PROT_TLS1_0_SERVER | SP_PROT_TLS1_1_SERVER)
            : (SP_PROT_SSL2_CLIENT | SP_PROT_SSL3_CLIENT |
               SP_PROT_TLS1_0_CLIENT | SP_PROT_TLS1_1_CLIENT));
    credentials.dwVersion = SCH_CREDENTIALS_VERSION;
    credentials.dwFlags = session->server
        ? SCH_USE_STRONG_CRYPTO
        : (SCH_CRED_MANUAL_CRED_VALIDATION | SCH_USE_STRONG_CRYPTO);
    if (session->server) {
        if (!session->identity_certificate) {
            set_text_error(session, TLS_ERROR_CERTIFICATE,
                "TLS server identity is not configured");
            return 0;
        }
        credentials.cCreds = 1;
        credentials.paCred = &session->identity_certificate;
    } else if (session->identity_certificate) {
        credentials.cCreds = 1;
        credentials.paCred = &session->identity_certificate;
    } else {
        credentials.dwFlags |= SCH_CRED_NO_DEFAULT_CREDS;
    }
    if (!session->server && !session->cache_id) {
        credentials.dwFlags |= SCH_CRED_DISABLE_RECONNECTS;
    }
    credentials.cTlsParameters = session->server ? 1 : 0;
    credentials.pTlsParameters = session->server ? &parameters : NULL;

    TimeStamp lifetime;
    SECURITY_STATUS status = AcquireCredentialsHandleW(
        NULL,
        UNISP_NAME_W,
        session->server ? SECPKG_CRED_INBOUND : SECPKG_CRED_OUTBOUND,
        NULL,
        &credentials,
        NULL,
        NULL,
        &session->credentials,
        &lifetime
    );
    if (status != SEC_E_OK) {
        int kind = TLS_ERROR_HANDSHAKE;
        if (status == SEC_E_UNSUPPORTED_FUNCTION || status == SEC_E_SECPKG_NOT_FOUND) {
            kind = TLS_ERROR_UNSUPPORTED;
        }

        set_error(session, kind, "Schannel could not acquire client credentials", (DWORD)status);
        return 0;
    }
    session->credentials_valid = 1;
    return 1;
}

int __koral_tls_identity_validate(const uint8_t *certificate_bytes,
                                  size_t certificate_length,
                                  const uint8_t *key_bytes, size_t key_length) {
  if (!certificate_bytes || certificate_length == 0 ||
      certificate_length > UINT32_MAX || !key_bytes || key_length == 0 ||
      key_length > UINT32_MAX) {
    set_text_error(NULL, TLS_ERROR_CERTIFICATE, "invalid TLS identity");
    return -1;
  }

  PCCERT_CONTEXT certificate = CertCreateCertificateContext(
      X509_ASN_ENCODING, certificate_bytes, (DWORD)certificate_length);
  NCRYPT_PROV_HANDLE provider = 0;
  NCRYPT_KEY_HANDLE private_key = 0;
  BCRYPT_KEY_HANDLE certificate_key = NULL;
  uint8_t *private_public = NULL;
  uint8_t *certificate_public = NULL;
  DWORD private_public_length = 0;
  DWORD certificate_public_length = 0;
  SECURITY_STATUS status =
      NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0);
  if (status == SEC_E_OK) {
    status = NCryptImportKey(provider, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, NULL,
                             &private_key, (PBYTE)key_bytes, (DWORD)key_length,
                             NCRYPT_SILENT_FLAG);
  }
  LPCWSTR public_blob = BCRYPT_RSAPUBLIC_BLOB;
  if (certificate &&
      strcmp(certificate->pCertInfo->SubjectPublicKeyInfo.Algorithm.pszObjId,
             szOID_ECC_PUBLIC_KEY) == 0) {
    public_blob = BCRYPT_ECCPUBLIC_BLOB;
  }
  if (status == SEC_E_OK) {
    status = NCryptExportKey(private_key, 0, public_blob, NULL, NULL, 0,
                             &private_public_length, 0);
  }
  if (status == SEC_E_OK && private_public_length != 0) {
    private_public = (uint8_t *)malloc(private_public_length);
    status =
        private_public
            ? NCryptExportKey(private_key, 0, public_blob, NULL, private_public,
                              private_public_length, &private_public_length, 0)
            : NTE_NO_MEMORY;
  }
  BOOL imported =
      certificate && status == SEC_E_OK &&
      CryptImportPublicKeyInfoEx2(X509_ASN_ENCODING,
                                  &certificate->pCertInfo->SubjectPublicKeyInfo,
                                  0, NULL, &certificate_key);
  NTSTATUS bcrypt_status =
      imported ? BCryptExportKey(certificate_key, NULL, public_blob, NULL, 0,
                                 &certificate_public_length, 0)
               : STATUS_INVALID_PARAMETER;
  if (bcrypt_status == 0 && certificate_public_length != 0) {
    certificate_public = (uint8_t *)malloc(certificate_public_length);
    bcrypt_status =
        certificate_public
            ? BCryptExportKey(certificate_key, NULL, public_blob,
                              certificate_public, certificate_public_length,
                              &certificate_public_length, 0)
            : STATUS_NO_MEMORY;
  }
  int matches =
      bcrypt_status == 0 &&
      private_public_length == certificate_public_length &&
      memcmp(private_public, certificate_public, private_public_length) == 0;
  if (!matches) {
    set_text_error(NULL, TLS_ERROR_CERTIFICATE,
                   "TLS certificate and private key do not match");
  }
  free(private_public);
  free(certificate_public);
  if (certificate_key)
    BCryptDestroyKey(certificate_key);
  if (private_key)
    NCryptFreeObject(private_key);
  if (provider)
    NCryptFreeObject(provider);
  if (certificate)
    CertFreeCertificateContext(certificate);
  return matches ? 0 : -1;
}

static BOOL CALLBACK resolve_schannel_provider(
    CRYPT_PRIVATE_KEY_INFO *private_key_info,
    HCRYPTPROV *provider,
    void *argument
) {
    (void)private_key_info;
    *provider = *(HCRYPTPROV *)argument;
    return TRUE;
}

int __koral_tls_session_set_identity(koral_tls_session *session,
                                     const uint8_t *certificate_bytes,
                                     size_t certificate_length,
                                     const uint8_t *key_bytes,
                                     size_t key_length) {
  if (!session || session->configured || !certificate_bytes ||
      certificate_length == 0 || certificate_length > UINT32_MAX ||
      !key_bytes || key_length == 0 || key_length > UINT32_MAX) {
    set_text_error(session, TLS_ERROR_CERTIFICATE, "invalid TLS identity");
    return -1;
  }

  HCERTSTORE identity_store =
      CertOpenStore(CERT_STORE_PROV_MEMORY, 0, (HCRYPTPROV_LEGACY)0,
                    CERT_STORE_CREATE_NEW_FLAG, NULL);
  PCCERT_CONTEXT source = CertCreateCertificateContext(
      X509_ASN_ENCODING, certificate_bytes, (DWORD)certificate_length);
  PCCERT_CONTEXT certificate = NULL;
  BOOL stored =
      identity_store && source &&
      CertAddCertificateContextToStore(identity_store, source,
                                       CERT_STORE_ADD_ALWAYS, &certificate);
  if (source)
    CertFreeCertificateContext(source);
  if (!stored || !certificate) {
    if (identity_store)
      CertCloseStore(identity_store, CERT_CLOSE_STORE_FORCE_FLAG);
    set_error(session, TLS_ERROR_CERTIFICATE,
              "Windows rejected TLS leaf certificate", GetLastError());
    return -1;
  }
  if (strcmp(
          certificate->pCertInfo->SubjectPublicKeyInfo.Algorithm.pszObjId,
          szOID_RSA_RSA
      ) == 0) {
    LONG key_number = InterlockedIncrement(&koral_tls_key_counter);
    _snwprintf(
        session->legacy_key_container,
        ARRAYSIZE(session->legacy_key_container),
        L"KoralTLS-%lx-%lx",
        (unsigned long)GetCurrentProcessId(),
        (unsigned long)key_number
    );
    session->legacy_key_container[
        ARRAYSIZE(session->legacy_key_container) - 1
    ] = L'\0';
    if (!CryptAcquireContextW(
            &session->legacy_key_provider,
            session->legacy_key_container,
            MS_DEF_RSA_SCHANNEL_PROV_W,
            PROV_RSA_SCHANNEL,
            CRYPT_NEWKEYSET | CRYPT_SILENT
        )) {
      CertFreeCertificateContext(certificate);
      CertCloseStore(identity_store, CERT_CLOSE_STORE_FORCE_FLAG);
      set_error(
          session,
          TLS_ERROR_CERTIFICATE,
          "Windows could not create a Schannel key container",
          GetLastError()
      );
      return -1;
    }

    CRYPT_PKCS8_IMPORT_PARAMS import;
    memset(&import, 0, sizeof(import));
    import.PrivateKey.cbData = (DWORD)key_length;
    import.PrivateKey.pbData = (BYTE *)key_bytes;
    import.pResolvehCryptProvFunc = resolve_schannel_provider;
    import.pVoidResolveFunc = &session->legacy_key_provider;
    CRYPT_KEY_PROV_INFO provider_info;
    memset(&provider_info, 0, sizeof(provider_info));
    provider_info.pwszContainerName = session->legacy_key_container;
    provider_info.pwszProvName = MS_DEF_RSA_SCHANNEL_PROV_W;
    provider_info.dwProvType = PROV_RSA_SCHANNEL;
    provider_info.dwKeySpec = AT_KEYEXCHANGE;
    if (!CryptImportPKCS8(import, 0, NULL, NULL) ||
        !CertSetCertificateContextProperty(
            certificate,
            CERT_KEY_PROV_INFO_PROP_ID,
            0,
            &provider_info
        )) {
      DWORD error = GetLastError();
      HCRYPTPROV provider = session->legacy_key_provider;
      session->legacy_key_provider = 0;
      CertFreeCertificateContext(certificate);
      CertCloseStore(identity_store, CERT_CLOSE_STORE_FORCE_FLAG);
      if (provider) {
        CryptReleaseContext(provider, 0);
        CryptAcquireContextW(
            &provider,
            session->legacy_key_container,
            MS_DEF_RSA_SCHANNEL_PROV_W,
            PROV_RSA_SCHANNEL,
            CRYPT_DELETEKEYSET
        );
      }
      session->legacy_key_container[0] = L'\0';
      set_error(
          session,
          TLS_ERROR_CERTIFICATE,
          "Windows could not import the Schannel private key",
          error
      );
      return -1;
    }
    session->identity_store = identity_store;
    session->identity_certificate = certificate;
    return 0;
  }
  SECURITY_STATUS key_status = NCryptOpenStorageProvider(
      &session->key_provider, MS_KEY_STORAGE_PROVIDER, 0);
  if (key_status != SEC_E_OK) {
    CertFreeCertificateContext(certificate);
    CertCloseStore(identity_store, CERT_CLOSE_STORE_FORCE_FLAG);
    set_error(session, TLS_ERROR_CERTIFICATE,
              "Windows could not open key storage provider", (DWORD)key_status);
    return -1;
  }
  key_status =
      NCryptImportKey(session->key_provider, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB,
                      NULL, &session->private_key_handle, (PBYTE)key_bytes,
                      (DWORD)key_length, NCRYPT_SILENT_FLAG);
  if (key_status != SEC_E_OK || !CertSetCertificateContextProperty(
                                    certificate, CERT_NCRYPT_KEY_HANDLE_PROP_ID,
                                    0, &session->private_key_handle)) {
    NCryptFreeObject(session->key_provider);
    session->key_provider = 0;
    CertFreeCertificateContext(certificate);
    CertCloseStore(identity_store, CERT_CLOSE_STORE_FORCE_FLAG);
    set_error(session, TLS_ERROR_CERTIFICATE,
              "Windows could not attach private key to certificate",
              key_status != SEC_E_OK ? (DWORD)key_status : GetLastError());
    return -1;
  }
  session->identity_store = identity_store;
  session->identity_certificate = certificate;
  return 0;
}

int __koral_tls_session_add_identity_chain_certificate(
    koral_tls_session *session, const uint8_t *bytes, size_t length) {
  if (!session || !session->identity_certificate || !bytes || length == 0 ||
      length > UINT32_MAX) {
    set_text_error(session, TLS_ERROR_CERTIFICATE,
                   "invalid TLS chain certificate");
    return -1;
  }
  PCCERT_CONTEXT certificate =
      CertCreateCertificateContext(X509_ASN_ENCODING, bytes, (DWORD)length);
  if (!certificate)
    return -1;
  BOOL added = CertAddCertificateContextToStore(
      session->identity_store, certificate, CERT_STORE_ADD_ALWAYS, NULL);
  CertFreeCertificateContext(certificate);
  if (!added)
    return -1;
  return 0;
}

int __koral_tls_session_set_client_auth(
    koral_tls_session *session,
    int32_t mode,
    int32_t system_roots
) {
    if (!session || !session->server || mode < 0 || mode > 2) return -1;
    session->client_auth_mode = mode;
    session->system_roots = system_roots;
    return 0;
}

int __koral_tls_session_set_server_tickets(
    koral_tls_session *session,
    int32_t enabled
) {
    if (!session || !session->server) return -1;
    if (!enabled) {
        set_text_error(
            session,
            TLS_ERROR_UNSUPPORTED,
            "Schannel does not expose a controllable server ticket policy"
        );
        return -1;
    }
    return 0;
}

int __koral_tls_session_add_root(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    if (!session || session->configured || !session->roots || !bytes ||
        length == 0 || length > UINT32_MAX) {
        if (session) {
            set_text_error(
                session,
                TLS_ERROR_CERTIFICATE,
                "custom trust root cannot be added in the current state"
            );
        }
        return -1;
    }
    PCCERT_CONTEXT certificate = CertCreateCertificateContext(
        X509_ASN_ENCODING,
        bytes,
        (DWORD)length
    );
    if (!certificate) {
        set_error(
            session,
            TLS_ERROR_CERTIFICATE,
            "Windows rejected custom trust root",
            GetLastError()
        );
        return -1;
    }
    BOOL added = CertAddCertificateContextToStore(
        session->roots,
        certificate,
        CERT_STORE_ADD_REPLACE_EXISTING,
        NULL
    );
    CertFreeCertificateContext(certificate);
    if (!added) {
        set_error(
            session,
            TLS_ERROR_CERTIFICATE,
            "Windows could not add custom trust root",
            GetLastError()
        );
        return -1;
    }
    ++session->custom_root_count;
    return 0;
}

int __koral_tls_session_add_alpn(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    if (!session || session->configured) {
        if (session) {
            set_text_error(
                session,
                TLS_ERROR_OTHER,
                "ALPN cannot be changed in the current state"
            );
        }
        return -1;
    }
    if (!bytes || length == 0 || length > 255) {
        set_text_error(
            session,
            TLS_ERROR_PROTOCOL,
            "ALPN protocol must contain 1..255 bytes"
        );
        return -1;
    }
    for (size_t index = 0; index < length; ++index) {
        if (bytes[index] == 0 || bytes[index] > 0x7f) {
            set_text_error(
                session,
                TLS_ERROR_PROTOCOL,
                "Schannel ALPN identifiers must be non-NUL ASCII bytes"
            );
            return -1;
        }
    }
#ifdef SCH_CRED_MAX_SUPPORTED_ALPN_IDS
    if (session->alpn_count >= SCH_CRED_MAX_SUPPORTED_ALPN_IDS) {
        set_text_error(session, TLS_ERROR_PROTOCOL, "too many ALPN protocols for Schannel");
        return -1;
    }
#endif
    if (session->alpn_count == session->alpn_capacity) {
        DWORD old_capacity = session->alpn_capacity;
        DWORD capacity = old_capacity ? old_capacity * 2 : 8;
        if (capacity < old_capacity ||
            SIZE_MAX / capacity < sizeof(UNICODE_STRING) ||
            SIZE_MAX / capacity < sizeof(WCHAR *)) {
            set_text_error(session, TLS_ERROR_OTHER, "ALPN list is too large");
            return -1;
        }
        UNICODE_STRING *alpn = (UNICODE_STRING *)realloc(
            session->alpn,
            (size_t)capacity * sizeof(*alpn)
        );
        if (!alpn) {
            set_text_error(session, TLS_ERROR_OTHER, "out of memory");
            return -1;
        }
        session->alpn = alpn;
        WCHAR **storage = (WCHAR **)realloc(
            session->alpn_storage,
            (size_t)capacity * sizeof(*storage)
        );
        if (!storage) {
            set_text_error(session, TLS_ERROR_OTHER, "out of memory");
            return -1;
        }
        session->alpn_storage = storage;
        session->alpn_capacity = capacity;
    }
    WCHAR *storage = (WCHAR *)malloc((length + 1) * sizeof(*storage));
    if (!storage) {
        set_text_error(session, TLS_ERROR_OTHER, "out of memory");
        return -1;
    }
    for (size_t index = 0; index < length; ++index) {
        storage[index] = (WCHAR)bytes[index];
    }
    storage[length] = L'\0';
    uint8_t *wire = (uint8_t *)realloc(
        session->alpn_wire,
        session->alpn_length + length + 1
    );
    if (!wire) {
        free(storage);
        set_text_error(session, TLS_ERROR_OTHER, "out of memory");
        return -1;
    }
    session->alpn_wire = wire;
    session->alpn_wire[session->alpn_length++] = (uint8_t)length;
    memcpy(session->alpn_wire + session->alpn_length, bytes, length);
    session->alpn_length += length;
    DWORD index = session->alpn_count++;
    session->alpn_storage[index] = storage;
    session->alpn[index].Length = (USHORT)(length * sizeof(WCHAR));
    session->alpn[index].MaximumLength = session->alpn[index].Length;
    session->alpn[index].Buffer = storage;
    return 0;
}

static int append_output_buffers(
    koral_tls_session *session,
    const SecBufferDesc *description,
    DWORD kind
) {
    for (ULONG index = 0; index < description->cBuffers; ++index) {
        const SecBuffer *buffer = &description->pBuffers[index];
        if ((buffer->BufferType & ~SECBUFFER_ATTRMASK) != kind ||
            buffer->cbBuffer == 0) {
            continue;
        }
        if (!buffer->pvBuffer ||
            !buffer_append(&session->output, buffer->pvBuffer, buffer->cbBuffer)) {
            set_text_error(session, TLS_ERROR_OTHER, "out of memory while buffering TLS output");
            return 0;
        }
    }
    return 1;
}

static void free_sspi_output(SecBufferDesc *description) {
    for (ULONG index = 0; index < description->cBuffers; ++index) {
        if (description->pBuffers[index].pvBuffer) {
            FreeContextBuffer(description->pBuffers[index].pvBuffer);
            description->pBuffers[index].pvBuffer = NULL;
        }
        description->pBuffers[index].cbBuffer = 0;
    }
}

static size_t sspi_extra(const SecBufferDesc *description) {
    for (ULONG index = 0; index < description->cBuffers; ++index) {
        if ((description->pBuffers[index].BufferType & ~SECBUFFER_ATTRMASK) ==
            SECBUFFER_EXTRA) {
            return (size_t)description->pBuffers[index].cbBuffer;
        }
    }
    return 0;
}

static void capture_server_alpn(
    koral_tls_session *session
) {
    if (!session->server ||
        session->selected_alpn_length != 0 ||
        session->input.length < 9) {
        return;
    }
    const uint8_t *record = session->input.data;
    size_t record_length =
        5 + ((size_t)record[3] << 8) + record[4];
    if (record[0] != 22 ||
        record_length > session->input.length ||
        record[5] != 1) {
        return;
    }
    size_t handshake_length =
        ((size_t)record[6] << 16) +
        ((size_t)record[7] << 8) +
        record[8];
    size_t at = 9;
    size_t end = at + handshake_length;
    if (handshake_length < 34 || end > record_length) {
        return;
    }
    at += 34;
    if (at >= end) {
        return;
    }
    size_t session_id_length = record[at++];
    if (session_id_length > end - at) {
        return;
    }
    at += session_id_length;
    if (end - at < 2) {
        return;
    }
    size_t cipher_length = ((size_t)record[at] << 8) + record[at + 1];
    at += 2;
    if (cipher_length > end - at) {
        return;
    }
    at += cipher_length;
    if (at >= end) {
        return;
    }
    size_t compression_length = record[at++];
    if (compression_length > end - at || end - at < 2) {
        return;
    }
    at += compression_length;
    size_t extensions_length = ((size_t)record[at] << 8) + record[at + 1];
    at += 2;
    if (extensions_length > end - at) {
        return;
    }
    size_t extensions_end = at + extensions_length;
    while (extensions_end - at >= 4) {
        uint16_t extension =
            ((uint16_t)record[at] << 8) | record[at + 1];
        size_t extension_length =
            ((size_t)record[at + 2] << 8) + record[at + 3];
        at += 4;
        if (extension_length > extensions_end - at) {
            return;
        }
        if (extension == 16 && extension_length >= 2) {
            size_t protocols_length =
                ((size_t)record[at] << 8) + record[at + 1];
            size_t protocols_at = at + 2;
            size_t protocols_end = protocols_at + protocols_length;
            if (protocols_length + 2 != extension_length ||
                protocols_end > extensions_end) {
                return;
            }
            for (size_t server_at = 0;
                 server_at < session->alpn_length;) {
                size_t server_length = session->alpn_wire[server_at++];
                for (size_t client_at = protocols_at;
                     client_at < protocols_end;) {
                    size_t client_length = record[client_at++];
                    if (client_length > protocols_end - client_at) {
                        return;
                    }
                    if (server_length == client_length &&
                        memcmp(
                            session->alpn_wire + server_at,
                            record + client_at,
                            client_length
                        ) == 0) {
                        session->selected_alpn_length = server_length;
                        memcpy(
                            session->selected_alpn,
                            session->alpn_wire + server_at,
                            server_length
                        );
                        return;
                    }
                    client_at += client_length;
                }
                server_at += server_length;
            }
            return;
        }
        at += extension_length;
    }
}

static uint8_t *application_protocol_buffer(
    koral_tls_session *session,
    size_t *length
) {
    if (!length || !session || session->alpn_length == 0) {
        if (length) {
            *length = 0;
        }
        return NULL;
    }
    const size_t list_header = offsetof(
        SEC_APPLICATION_PROTOCOL_LIST,
        ProtocolList
    );
    const size_t lists_length = list_header + session->alpn_length;
    const size_t protocols_length =
        offsetof(SEC_APPLICATION_PROTOCOLS, ProtocolLists) + lists_length;
    if (lists_length > USHRT_MAX || protocols_length > ULONG_MAX) {
        set_text_error(session, TLS_ERROR_PROTOCOL, "ALPN list is too large");
        return NULL;
    }
    uint8_t *bytes = (uint8_t *)calloc(protocols_length, 1);
    if (!bytes) {
        set_text_error(session, TLS_ERROR_OTHER, "out of memory");
        return NULL;
    }
    SEC_APPLICATION_PROTOCOLS *protocols =
        (SEC_APPLICATION_PROTOCOLS *)bytes;
    protocols->ProtocolListsSize = (unsigned long)lists_length;
    protocols->ProtocolLists[0].ProtoNegoExt =
        SecApplicationProtocolNegotiationExt_ALPN;
    protocols->ProtocolLists[0].ProtocolListSize =
        (unsigned short)session->alpn_length;
    memcpy(
        protocols->ProtocolLists[0].ProtocolList,
        session->alpn_wire,
        session->alpn_length
    );
    *length = protocols_length;
    return bytes;
}

static int map_initialize_failure(koral_tls_session *session, SECURITY_STATUS status) {
    int kind = TLS_ERROR_HANDSHAKE;
    if (status == SEC_E_WRONG_PRINCIPAL) {
        kind = TLS_ERROR_HOST_MISMATCH;
    } else if (status == SEC_E_UNTRUSTED_ROOT ||
               status == SEC_E_CERT_UNKNOWN ||
               status == SEC_E_CERT_EXPIRED ||
               status == SEC_E_CERT_WRONG_USAGE) {
        kind = TLS_ERROR_CERTIFICATE;
    } else if (status == SEC_E_INVALID_TOKEN ||
        status == SEC_E_ILLEGAL_MESSAGE ||
        status == SEC_E_DECRYPT_FAILURE ||
        status == SEC_E_MESSAGE_ALTERED ||
        status == SEC_E_OUT_OF_SEQUENCE ||
        status == SEC_E_CONTEXT_EXPIRED) {
        kind = TLS_ERROR_PROTOCOL;
    } else if (status == SEC_E_UNSUPPORTED_FUNCTION ||
               status == SEC_E_SECPKG_NOT_FOUND) {
        kind = TLS_ERROR_UNSUPPORTED;
    }
    set_error(session, kind, "Schannel handshake failed", (DWORD)status);
    return -1;
}

static int initialize_security_context(
    koral_tls_session *session,
    koral_tls_buffer *source,
    int close_or_renegotiate
) {
    SecBuffer input_buffers[2];
    SecBuffer output_buffers[2];
    SecBufferDesc input_description;
    SecBufferDesc output_description;
    memset(input_buffers, 0, sizeof(input_buffers));
    memset(output_buffers, 0, sizeof(output_buffers));
    uint8_t *protocols = NULL;
    size_t protocols_length = 0;
    if (!session->context_valid &&
        !session->server &&
        session->alpn_length > 0) {
        protocols = application_protocol_buffer(session, &protocols_length);
        if (!protocols) {
            return -1;
        }
        input_buffers[0].BufferType = SECBUFFER_APPLICATION_PROTOCOLS;
        input_buffers[0].pvBuffer = protocols;
        input_buffers[0].cbBuffer = (ULONG)protocols_length;
        input_buffers[1].BufferType = SECBUFFER_EMPTY;
    } else {
        input_buffers[0].BufferType = SECBUFFER_TOKEN;
        input_buffers[0].pvBuffer = source->data;
        input_buffers[0].cbBuffer = (ULONG)source->length;
        input_buffers[1].BufferType = SECBUFFER_EMPTY;
    }
    output_buffers[0].BufferType =
        session->context_valid ? SECBUFFER_TOKEN : SECBUFFER_EMPTY;
    output_buffers[1].BufferType = SECBUFFER_EMPTY;
    input_description.ulVersion = SECBUFFER_VERSION;
    input_description.cBuffers = protocols ? 1 : 2;
    input_description.pBuffers = input_buffers;
    output_description.ulVersion = SECBUFFER_VERSION;
    output_description.cBuffers =
        session->context_valid ? 2 : 1;
    output_description.pBuffers = output_buffers;

    ULONG attributes = 0;
    TimeStamp lifetime;
    ULONG request =
        ISC_REQ_ALLOCATE_MEMORY |
        ISC_REQ_CONFIDENTIALITY |
        ISC_REQ_STREAM |
        ISC_REQ_SEQUENCE_DETECT |
        ISC_REQ_REPLAY_DETECT |
        ISC_REQ_EXTENDED_ERROR |
        ISC_REQ_MANUAL_CRED_VALIDATION;
    SecBufferDesc *security_input = protocols
        ? &input_description
        : (!session->context_valid
            ? NULL
            : (source->length == 0 && !session->closing
                ? NULL
                : &input_description));
    SECURITY_STATUS status = InitializeSecurityContextW(
        &session->credentials,
        session->context_valid ? &session->context : NULL,
        session->context_valid ? NULL : session->server_name,
        request,
        0,
        SECURITY_NATIVE_DREP,
        security_input,
        0,
        &session->context,
        &output_description,
        &attributes,
        &lifetime
    );
    free(protocols);
    if (status != SEC_E_INCOMPLETE_MESSAGE && !session->context_valid) {
        session->context_valid = 1;
    }
    if (status == SEC_I_COMPLETE_NEEDED || status == SEC_I_COMPLETE_AND_CONTINUE) {
        SECURITY_STATUS complete = CompleteAuthToken(&session->context, &output_description);
        if (complete != SEC_E_OK) {
            free_sspi_output(&output_description);
            return map_initialize_failure(session, complete);
        }
        status = status == SEC_I_COMPLETE_NEEDED
            ? SEC_E_OK
            : SEC_I_CONTINUE_NEEDED;
    }
    if (output_description.cBuffers != 0 &&
        !append_output_buffers(session, &output_description, SECBUFFER_TOKEN)) {
        free_sspi_output(&output_description);
        return -1;
    }
    free_sspi_output(&output_description);

    if (status == SEC_E_INCOMPLETE_MESSAGE) {
        return 0;
    }
    if (status == SEC_E_OK || status == SEC_I_CONTEXT_EXPIRED) {
        size_t extra = sspi_extra(&input_description);
        if (extra > source->length) {
            set_text_error(
                session,
                TLS_ERROR_PROTOCOL,
                "Schannel reported invalid unconsumed handshake data"
            );
            return -1;
        }
        buffer_consume(source, source->length - extra);
        if (close_or_renegotiate && session->closing) {
            session->closed = 1;
            return 1;
        }
        if (!verify_peer(session)) {
            return -1;
        }
        #ifdef SECPKG_ATTR_SESSION_INFO
        SecPkgContext_SessionInfo session_info;
        memset(&session_info, 0, sizeof(session_info));
        SECURITY_STATUS session_status = QueryContextAttributesW(
            &session->context,
            SECPKG_ATTR_SESSION_INFO,
            &session_info
        );
        if (session_status == SEC_E_OK) {
            session->session_reused =
                (session_info.dwFlags & SSL_SESSION_RECONNECT) != 0;
        }
        #endif
        session->established = 1;
        session->renegotiating = 0;
        return 1;
    }
    if (status == SEC_I_CONTINUE_NEEDED ||
        status == SEC_I_COMPLETE_AND_CONTINUE ||
        status == SEC_I_RENEGOTIATE) {
        size_t extra = sspi_extra(&input_description);
        if (extra > source->length) {
            set_text_error(
                session,
                TLS_ERROR_PROTOCOL,
                "Schannel reported invalid unconsumed handshake data"
            );
            return -1;
        }
        buffer_consume(source, source->length - extra);
        return 0;
    }
    return map_initialize_failure(session, status);
}

int __koral_tls_session_handshake(koral_tls_session *session) {
    if (!session || session->closed) {
        if (session) {
            set_text_error(session, TLS_ERROR_PROTOCOL, "TLS context is closed");
        }
        return -1;
    }
    if (!session->configured) {
        if (!acquire_credentials(session)) {
            return -1;
        }
        session->configured = 1;
    }
    if (!session->server) {
        return initialize_security_context(session, &session->input, 0);
    }
    capture_server_alpn(session);
    SecBuffer input_buffers[2];
    SecBuffer output_buffers[2];
    SecBufferDesc input_description;
    SecBufferDesc output_description;
    memset(input_buffers, 0, sizeof(input_buffers));
    memset(output_buffers, 0, sizeof(output_buffers));
    memset(&input_description, 0, sizeof(input_description));
    memset(&output_description, 0, sizeof(output_description));
    input_buffers[0].BufferType = SECBUFFER_TOKEN;
    input_buffers[0].pvBuffer = session->input.data;
    input_buffers[0].cbBuffer = (ULONG)session->input.length;
    input_buffers[1].BufferType = SECBUFFER_EMPTY;
    output_buffers[0].BufferType = SECBUFFER_TOKEN;
    output_buffers[1].BufferType = SECBUFFER_EMPTY;
    input_description.ulVersion = output_description.ulVersion = SECBUFFER_VERSION;
    input_description.cBuffers = output_description.cBuffers = 2;
    input_description.pBuffers = input_buffers;
    output_description.pBuffers = output_buffers;
    ULONG attributes = 0;
    TimeStamp lifetime;
    ULONG request = ASC_REQ_ALLOCATE_MEMORY | ASC_REQ_CONFIDENTIALITY |
        ASC_REQ_STREAM | ASC_REQ_SEQUENCE_DETECT | ASC_REQ_REPLAY_DETECT |
        ASC_REQ_EXTENDED_ERROR;
    if (session->client_auth_mode > 0) request |= ASC_REQ_MUTUAL_AUTH;
    SECURITY_STATUS status = AcceptSecurityContext(
        &session->credentials,
        session->context_valid ? &session->context : NULL,
        &input_description,
        request,
        SECURITY_NATIVE_DREP,
        &session->context,
        &output_description,
        &attributes,
        &lifetime
    );
    if (status != SEC_E_INCOMPLETE_MESSAGE) session->context_valid = 1;
    if (status == SEC_I_COMPLETE_NEEDED || status == SEC_I_COMPLETE_AND_CONTINUE) {
        SECURITY_STATUS complete = CompleteAuthToken(&session->context, &output_description);
        if (complete != SEC_E_OK) {
            free_sspi_output(&output_description);
            return map_initialize_failure(session, complete);
        }
        status = status == SEC_I_COMPLETE_NEEDED ? SEC_E_OK : SEC_I_CONTINUE_NEEDED;
    }
    if (!append_output_buffers(session, &output_description, SECBUFFER_TOKEN)) {
        free_sspi_output(&output_description);
        return -1;
    }
    free_sspi_output(&output_description);
    if (status == SEC_E_INCOMPLETE_MESSAGE) return 0;
    size_t extra = sspi_extra(&input_description);
    if (extra > session->input.length) {
        set_text_error(session, TLS_ERROR_PROTOCOL,
            "Schannel reported invalid unconsumed handshake data");
        return -1;
    }
    buffer_consume(&session->input, session->input.length - extra);
    if (status == SEC_E_OK) {
        if (session->client_auth_mode > 0 && !verify_peer(session)) return -1;
        session->established = 1;
        return 1;
    }
    if (status == SEC_I_CONTINUE_NEEDED || status == SEC_I_RENEGOTIATE) return 0;
    return map_initialize_failure(session, status);
}

int __koral_tls_session_input(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    if (!session || (length != 0 && !bytes)) {
        if (session) {
            set_text_error(session, TLS_ERROR_IO, "invalid TLS ciphertext input");
        }
        return -1;
    }
    if (length > ULONG_MAX - session->input.length) {
        set_text_error(session, TLS_ERROR_PROTOCOL, "TLS ciphertext input is too large");
        return -1;
    }
    if (!buffer_append(&session->input, bytes, length)) {
        set_text_error(session, TLS_ERROR_OTHER, "out of memory while buffering TLS input");
        return -1;
    }
    return 0;
}

int __koral_tls_session_output(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    if (!session || !valid_abi_output(out_length, out, capacity)) {
        return -1;
    }
    size_t count = session->output.length < capacity ? session->output.length : capacity;
    if (count != 0) {
        memcpy(out, session->output.data, count);
        buffer_consume(&session->output, count);
    }
    *out_length = count;
    return 0;
}

static int query_stream_sizes(
    koral_tls_session *session,
    SecPkgContext_StreamSizes *sizes
) {
    SECURITY_STATUS status = QueryContextAttributesW(
        &session->context,
        SECPKG_ATTR_STREAM_SIZES,
        sizes
    );
    if (status != SEC_E_OK) {
        set_error(
            session,
            TLS_ERROR_PROTOCOL,
            "Schannel could not report TLS record sizes",
            (DWORD)status
        );
        return 0;
    }
    return 1;
}

static int drain_plaintext(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    if (session->plaintext.length == 0) {
        return 0;
    }
    size_t count = session->plaintext.length < capacity
        ? session->plaintext.length
        : capacity;
    if (count != 0) {
        memcpy(out, session->plaintext.data, count);
        buffer_consume(&session->plaintext, count);
    }
    *out_length = count;
    return 1;
}

static int continue_renegotiation(koral_tls_session *session) {
    if (!session->renegotiation_input.length) {
        return 0;
    }
    return initialize_security_context(session, &session->renegotiation_input, 1);
}

static int requeue_renegotiation_remainder(koral_tls_session *session) {
    if (session->renegotiation_input.length == 0) {
        return 1;
    }
    if (!buffer_append(
            &session->input,
            session->renegotiation_input.data,
            session->renegotiation_input.length
        )) {
        set_text_error(
            session,
            TLS_ERROR_OTHER,
            "out of memory buffering TLS record remainder"
        );
        return 0;
    }
    buffer_release(&session->renegotiation_input);
    return 1;
}

int __koral_tls_session_read(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    if (!session || !session->established ||
        !valid_abi_output(out_length, out, capacity)) {
        if (session) {
            set_text_error(session, TLS_ERROR_PROTOCOL, "TLS read is not available");
        }
        return -1;
    }
    if (drain_plaintext(session, out, capacity, out_length)) {
        return 1;
    }
    if (session->renegotiating) {
        int continuation = continue_renegotiation(session);
        if (continuation < 0) {
            return -1;
        }
        if (continuation == 1) {
            if (!requeue_renegotiation_remainder(session)) {
                return -1;
            }
            return __koral_tls_session_read(session, out, capacity, out_length);
        }
        if (session->renegotiation_input.length != 0) {
            return 0;
        }
    }
    if (session->input.length == 0) {
        return 0;
    }

    size_t original_length = session->input.length;
    SecBuffer buffers[4];
    SecBufferDesc description;
    memset(buffers, 0, sizeof(buffers));
    buffers[0].BufferType = SECBUFFER_DATA;
    buffers[0].cbBuffer = (ULONG)original_length;
    buffers[0].pvBuffer = session->input.data;
    buffers[1].BufferType = SECBUFFER_EMPTY;
    buffers[2].BufferType = SECBUFFER_EMPTY;
    buffers[3].BufferType = SECBUFFER_EMPTY;
    description.ulVersion = SECBUFFER_VERSION;
    description.cBuffers = 4;
    description.pBuffers = buffers;
    ULONG sequence = 0;
    SECURITY_STATUS status = DecryptMessage(&session->context, &description, sequence, NULL);
    if (status == SEC_E_INCOMPLETE_MESSAGE) {
        return 0;
    }

    size_t extra = sspi_extra(&description);
    if (extra > original_length) {
        set_text_error(session, TLS_ERROR_PROTOCOL, "Schannel reported invalid TLS record remainder");
        return -1;
    }
    for (ULONG index = 0; index < description.cBuffers; ++index) {
        SecBuffer *buffer = &description.pBuffers[index];
        if ((status == SEC_E_OK || status == SEC_I_RENEGOTIATE) &&
            (buffer->BufferType & ~SECBUFFER_ATTRMASK) == SECBUFFER_DATA &&
            buffer->cbBuffer != 0) {
            if (!buffer->pvBuffer ||
                !buffer_append(&session->plaintext, buffer->pvBuffer, buffer->cbBuffer)) {
                set_text_error(
                    session,
                    TLS_ERROR_OTHER,
                    "out of memory while buffering decrypted TLS data"
                );
                return -1;
            }
        }
    }
    if (status == SEC_I_RENEGOTIATE) {
        session->renegotiating = 1;
        int copied_token = 0;
        for (ULONG index = 0; index < description.cBuffers; ++index) {
            SecBuffer *buffer = &description.pBuffers[index];
            if ((buffer->BufferType & ~SECBUFFER_ATTRMASK) == SECBUFFER_TOKEN &&
                buffer->cbBuffer != 0) {
                if (!buffer->pvBuffer ||
                    !buffer_append(
                        &session->renegotiation_input,
                        buffer->pvBuffer,
                        buffer->cbBuffer
                    )) {
                    set_text_error(
                        session,
                        TLS_ERROR_OTHER,
                        "out of memory during TLS renegotiation"
                    );
                    return -1;
                }
                copied_token = 1;
            }
        }
        size_t consumed = original_length - extra;
        if (!copied_token && extra != 0) {
            if (extra > original_length ||
                !buffer_append(
                    &session->renegotiation_input,
                    session->input.data + original_length - extra,
                    extra
                )) {
                set_text_error(session, TLS_ERROR_OTHER, "out of memory during TLS renegotiation");
                return -1;
            }
            consumed = original_length;
            copied_token = 1;
        }
        if (!copied_token) {
            if (session->plaintext.length != 0) {
                session->renegotiating = 0;
            } else {
                set_text_error(
                    session,
                    TLS_ERROR_PROTOCOL,
                    "Schannel requested TLS renegotiation without an input token"
                );
                return -1;
            }
        }
        buffer_consume(&session->input, consumed);
        if (session->renegotiating) {
            int continuation = continue_renegotiation(session);
            if (continuation < 0) {
                return -1;
            }
            if (continuation == 1) {
                if (!requeue_renegotiation_remainder(session)) {
                    return -1;
                }
                return __koral_tls_session_read(
                    session,
                    out,
                    capacity,
                    out_length
                );
            }
        }
    }
    if (status != SEC_I_RENEGOTIATE) {
        buffer_consume(&session->input, original_length - extra);
    }
    if (status == SEC_E_OK || status == SEC_I_RENEGOTIATE) {
        if (session->plaintext.length != 0) {
            drain_plaintext(session, out, capacity, out_length);
            return 1;
        }
        return 0;
    }
    if (status == SEC_I_CONTEXT_EXPIRED) {
        session->closed = 1;
        return 2;
    }
    int kind = TLS_ERROR_PROTOCOL;
    if (status == SEC_E_INSUFFICIENT_MEMORY) {
        kind = TLS_ERROR_OTHER;
    }
    set_error(session, kind, "Schannel could not decrypt TLS data", (DWORD)status);
    return -1;
}

int __koral_tls_session_write(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length,
    size_t *out_length
) {
    if (!out_length) {
        return -1;
    }
    *out_length = 0;
    if (!session || !session->established || (!bytes && length != 0)) {
        if (session) {
            set_text_error(session, TLS_ERROR_PROTOCOL, "TLS write is not available");
        }
        return -1;
    }
    if (session->renegotiating) {
        int continuation = continue_renegotiation(session);
        return continuation < 0 ? -1 : 0;
    }
    if (length == 0) {
        return 1;
    }
    SecPkgContext_StreamSizes sizes;
    if (!query_stream_sizes(session, &sizes)) {
        return -1;
    }
    size_t accepted = length;
    if (accepted > sizes.cbMaximumMessage) {
        accepted = sizes.cbMaximumMessage;
    }
    size_t record_length = (size_t)sizes.cbHeader + accepted;
    if (record_length < accepted ||
        record_length + (size_t)sizes.cbTrailer < record_length) {
        set_text_error(session, TLS_ERROR_PROTOCOL, "TLS record buffer is too large");
        return -1;
    }
    record_length += (size_t)sizes.cbTrailer;
    uint8_t *record = (uint8_t *)malloc(record_length ? record_length : 1);
    if (!record) {
        set_text_error(session, TLS_ERROR_OTHER, "out of memory");
        return -1;
    }
    memcpy(record + sizes.cbHeader, bytes, accepted);
    SecBuffer buffers[4];
    SecBufferDesc description;
    memset(buffers, 0, sizeof(buffers));
    buffers[0].BufferType = SECBUFFER_STREAM_HEADER;
    buffers[0].cbBuffer = sizes.cbHeader;
    buffers[0].pvBuffer = record;
    buffers[1].BufferType = SECBUFFER_DATA;
    buffers[1].cbBuffer = (ULONG)accepted;
    buffers[1].pvBuffer = record + sizes.cbHeader;
    buffers[2].BufferType = SECBUFFER_STREAM_TRAILER;
    buffers[2].cbBuffer = sizes.cbTrailer;
    buffers[2].pvBuffer = record + sizes.cbHeader + accepted;
    buffers[3].BufferType = SECBUFFER_EMPTY;
    description.ulVersion = SECBUFFER_VERSION;
    description.cBuffers = 4;
    description.pBuffers = buffers;
    SECURITY_STATUS status = EncryptMessage(&session->context, 0, &description, 0);
    if (status != SEC_E_OK) {
        free(record);
        set_error(session, TLS_ERROR_PROTOCOL, "Schannel could not encrypt TLS data", (DWORD)status);
        return -1;
    }
    int appended = 1;
    for (ULONG index = 0; index < description.cBuffers; ++index) {
        const SecBuffer *buffer = &description.pBuffers[index];
        DWORD buffer_type = buffer->BufferType & ~SECBUFFER_ATTRMASK;
        if (buffer_type == SECBUFFER_STREAM_HEADER ||
            buffer_type == SECBUFFER_DATA ||
            buffer_type == SECBUFFER_STREAM_TRAILER) {
            if (buffer->cbBuffer != 0 &&
                (!buffer->pvBuffer ||
                 !buffer_append(
                     &session->output,
                     buffer->pvBuffer,
                     buffer->cbBuffer
                 ))) {
                appended = 0;
                break;
            }
        }
    }
    free(record);
    if (!appended) {
        set_text_error(session, TLS_ERROR_OTHER, "out of memory while buffering encrypted TLS data");
        return -1;
    }
    *out_length = accepted;
    return 1;
}

int __koral_tls_session_close_notify(koral_tls_session *session) {
    if (!session || !session->established) {
        if (session) {
            set_text_error(session, TLS_ERROR_PROTOCOL, "TLS close_notify is not available");
        }
        return -1;
    }
    if (session->closed) {
        return 1;
    }
    if (!session->closing) {
        DWORD shutdown_token = SCHANNEL_SHUTDOWN;
        SecBuffer buffer;
        SecBufferDesc description;
        memset(&buffer, 0, sizeof(buffer));
        buffer.BufferType = SECBUFFER_TOKEN;
        buffer.cbBuffer = sizeof(shutdown_token);
        buffer.pvBuffer = &shutdown_token;
        description.ulVersion = SECBUFFER_VERSION;
        description.cBuffers = 1;
        description.pBuffers = &buffer;
        SECURITY_STATUS status = ApplyControlToken(&session->context, &description);
        if (status != SEC_E_OK) {
            set_error(
                session,
                TLS_ERROR_PROTOCOL,
                "Schannel rejected TLS close_notify",
                (DWORD)status
            );
            return -1;
        }
        session->closing = 1;
    }
    if (session->server) {
        int status = __koral_tls_session_handshake(session);
        if (status == 1) {
            session->closed = 1;
        }
        return status;
    }
    return initialize_security_context(session, &session->input, 1);
}

int __koral_tls_session_alpn(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    if (!session || !valid_abi_output(out_length, out, capacity)) {
        return -1;
    }

    SecPkgContext_ApplicationProtocol protocol;
    memset(&protocol, 0, sizeof(protocol));
    SECURITY_STATUS status = QueryContextAttributesW(
        &session->context,
        SECPKG_ATTR_APPLICATION_PROTOCOL,
        &protocol
    );
    if (status != SEC_E_OK) {
        if (!session->established) {
            return 0;
        }
        set_error(
            session,
            TLS_ERROR_PROTOCOL,
            "Schannel could not report the negotiated ALPN protocol",
            (DWORD)status
        );
        return -1;
    }
    if (protocol.ProtocolIdSize == 0) {
        if (session->selected_alpn_length == 0) {
            return 0;
        }
        if (session->selected_alpn_length > capacity) {
            set_text_error(
                session,
                TLS_ERROR_OTHER,
                "ALPN output buffer is too small"
            );
            return -1;
        }
        memcpy(out, session->selected_alpn, session->selected_alpn_length);
        *out_length = session->selected_alpn_length;
        return 0;
    }
    if ((size_t)protocol.ProtocolIdSize > capacity) {
        set_text_error(session, TLS_ERROR_OTHER, "ALPN output buffer is too small");
        return -1;
    }
    memcpy(out, protocol.ProtocolId, protocol.ProtocolIdSize);
    *out_length = protocol.ProtocolIdSize;
    return 0;
}

int __koral_tls_session_reused(koral_tls_session *session) {
    return session ? session->session_reused : 0;
}

int __koral_tls_session_peer_count(koral_tls_session *session) {
    if (!session) {
        return -1;
    }
    if (session->peer_certificate_count == 0 && session->server &&
        session->client_auth_mode != 2) {
        return 0;
    }
    if (session->peer_certificate_count == 0 ||
        session->peer_certificate_count > INT_MAX) {
        if (session) {
            set_text_error(
                session,
                TLS_ERROR_CERTIFICATE,
                "Schannel did not provide a TLS peer chain"
            );
        }
        return -1;
    }
    return (int)session->peer_certificate_count;
}

int __koral_tls_session_peer_der(
    koral_tls_session *session,
    int index,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    if (!out_length) {
        return -1;
    }
    *out_length = 0;
    if (!session || index < 0 ||
        (DWORD)index >= session->peer_certificate_count ||
        (capacity == 0 && session->peer_certificates[index].length != 0) ||
        !out) {
        if (session) {
            set_text_error(
                session,
                TLS_ERROR_CERTIFICATE,
                "Schannel returned an invalid TLS peer certificate"
            );
        }
        return -1;
    }
    koral_tls_certificate *certificate = &session->peer_certificates[index];
    if (certificate->length > capacity) {
        set_text_error(
            session,
            TLS_ERROR_OTHER,
            "TLS peer certificate output buffer is too small"
        );
        return -1;
    }
    if (certificate->length != 0) {
        memcpy(out, certificate->data, certificate->length);
    }
    *out_length = certificate->length;
    return 0;
}

int __koral_tls_session_error_kind(koral_tls_session *session) {
    return session ? session->error_kind : TLS_ERROR_UNSUPPORTED;
}

int __koral_tls_session_error_detail(
    koral_tls_session *session,
    char *out,
    size_t capacity
) {
    if (!session) {
        return __koral_tls_last_global_error(out, capacity);
    }
    size_t length = bounded_string_length(
        session->error_detail,
        sizeof(session->error_detail) - 1
    );
    size_t count = length < capacity ? length : capacity;
    if (count != 0 && out) {
        memcpy(out, session->error_detail, count);
    }
    return (int)(out || count == 0 ? count : 0);
}

void __koral_tls_session_free(koral_tls_session *session) {
    if (!session) {
        return;
    }
    if (session->context_valid) {
        DeleteSecurityContext(&session->context);
    }
    if (session->credentials_valid) {
        FreeCredentialsHandle(&session->credentials);
    }
    if (session->roots) {
        CertCloseStore(session->roots, 0);
    }
    if (session->identity_certificate) {
        CertFreeCertificateContext(session->identity_certificate);
    }
    if (session->identity_store) {
        CertCloseStore(session->identity_store, CERT_CLOSE_STORE_FORCE_FLAG);
    }
    if (session->legacy_key_provider) {
        CryptReleaseContext(session->legacy_key_provider, 0);
    }
    if (session->legacy_key_container[0] != L'\0') {
        HCRYPTPROV discarded = 0;
        CryptAcquireContextW(
            &discarded,
            session->legacy_key_container,
            MS_DEF_RSA_SCHANNEL_PROV_W,
            PROV_RSA_SCHANNEL,
            CRYPT_DELETEKEYSET
        );
    }
    if (session->private_key_handle) {
        NCryptFreeObject(session->private_key_handle);
    }
    if (session->key_provider) {
        NCryptFreeObject(session->key_provider);
    }
    for (DWORD index = 0; index < session->alpn_count; ++index) {
        free(session->alpn_storage[index]);
    }
    free(session->alpn_storage);
    free(session->alpn);
    free(session->alpn_wire);
    free(session->server_name);
    buffer_release(&session->input);
    buffer_release(&session->output);
    buffer_release(&session->plaintext);
    buffer_release(&session->renegotiation_input);
    free_peer_certificates(session);
    free(session);
}
