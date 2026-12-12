#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct koral_tls_session {
    SSL_CTX *context;
    SSL *ssl;
    BIO *input;
    BIO *output;
    uint8_t *alpn;
    size_t alpn_length;
    int error_kind;
    char error_detail[512];
    int configured;
    int closed;
} koral_tls_session;

static _Thread_local char koral_tls_global_error[512];

void __koral_tls_session_free(koral_tls_session *session);

static void set_openssl_error(koral_tls_session *session, int kind, const char *prefix) {
    char errors[256] = "";
    unsigned long code = ERR_peek_last_error();
    if (code != 0) {
        ERR_error_string_n(code, errors, sizeof(errors));
    }
    if (session) {
        session->error_kind = kind;
        snprintf(
            session->error_detail,
            sizeof(session->error_detail),
            "%s%s%s",
            prefix,
            errors[0] ? ": " : "",
            errors
        );
    } else {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "%s%s%s",
            prefix,
            errors[0] ? ": " : "",
            errors
        );
    }
    ERR_clear_error();
}

static X509 *certificate_from_bytes(const uint8_t *bytes, size_t length) {
    BIO *bio = BIO_new_mem_buf(bytes, (int)length);
    if (!bio) {
        return NULL;
    }
    X509 *certificate = NULL;
    if (length >= 5 && memcmp(bytes, "-----", 5) == 0) {
        certificate = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    } else {
        const unsigned char *cursor = bytes;
        certificate = d2i_X509(NULL, &cursor, (long)length);
    }
    BIO_free(bio);
    return certificate;
}

int __koral_tls_certificate_to_der(
    const uint8_t *bytes,
    size_t length,
    int32_t encoding,
    uint8_t *out,
    size_t out_capacity,
    size_t *out_length
) {
    X509 *certificate = NULL;
    BIO *bio = BIO_new_mem_buf(bytes, (int)length);
    if (bio) {
        if (encoding == 1) {
            certificate = length >= 5 && memcmp(bytes, "-----", 5) == 0
                ? PEM_read_bio_X509(bio, NULL, NULL, NULL)
                : NULL;
        } else if (encoding == 0) {
            const unsigned char *cursor = bytes;
            certificate = d2i_X509(NULL, &cursor, (long)length);
        }
        BIO_free(bio);
    }
    if (!certificate) {
        set_openssl_error(NULL, 1, "OpenSSL rejected certificate");
        return -1;
    }
    int required = i2d_X509(certificate, NULL);
    if (required < 0 || (size_t)required > out_capacity) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "certificate output buffer too small"
        );
        X509_free(certificate);
        return -1;
    }
    unsigned char *cursor = out;
    int encoded = i2d_X509(certificate, &cursor);
    X509_free(certificate);
    if (encoded < 0) {
        set_openssl_error(NULL, 1, "OpenSSL could not encode certificate");
        return -1;
    }
    *out_length = (size_t)encoded;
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

koral_tls_session *__koral_tls_session_new(const uint8_t *server_name, size_t server_name_length) {
    if (server_name_length >= 65536) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "TLS server name is too long"
        );
        return NULL;
    }
    koral_tls_session *session = calloc(1, sizeof(*session));
    if (!session) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error), "out of memory");
        return NULL;
    }
    session->context = SSL_CTX_new(TLS_client_method());
    if (!session->context) {
        set_openssl_error(NULL, 0, "OpenSSL could not create client context");
        free(session);
        return NULL;
    }
    SSL_CTX_set_min_proto_version(session->context, TLS1_2_VERSION);
    SSL_CTX_set_verify(session->context, SSL_VERIFY_PEER, NULL);
    if (SSL_CTX_set_default_verify_paths(session->context) != 1) {
        set_openssl_error(NULL, 1, "OpenSSL could not load system trust roots");
        SSL_CTX_free(session->context);
        free(session);
        return NULL;
    }
    session->ssl = SSL_new(session->context);
    session->input = BIO_new(BIO_s_mem());
    session->output = BIO_new(BIO_s_mem());
    if (!session->ssl || !session->input || !session->output) {
        set_openssl_error(NULL, 6, "OpenSSL could not allocate TLS session");
        __koral_tls_session_free(session);
        return NULL;
    }
    SSL_set_bio(session->ssl, session->input, session->output);
    session->input = NULL;
    session->output = NULL;
    X509_VERIFY_PARAM *param = SSL_get0_param(session->ssl);
    char *name = malloc(server_name_length + 1);
    if (!param || !name) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error), "out of memory");
        __koral_tls_session_free(session);
        return NULL;
    }
    memcpy(name, server_name, server_name_length);
    name[server_name_length] = '\0';
    int result = SSL_set_tlsext_host_name(session->ssl, name);
    result = X509_VERIFY_PARAM_set1_host(param, name, server_name_length) ? result : 0;
    free(name);
    if (result != 1) {
        set_openssl_error(NULL, 2, "OpenSSL could not configure host verification");
        __koral_tls_session_free(session);
        return NULL;
    }
    SSL_set_connect_state(session->ssl);
    return session;
}

int __koral_tls_session_add_root(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    if (!session || !session->context) {
        return -1;
    }
    X509 *certificate = certificate_from_bytes(bytes, length);
    if (!certificate) {
        set_openssl_error(session, 1, "OpenSSL rejected custom trust root");
        return -1;
    }
    X509_STORE *store = SSL_CTX_get_cert_store(session->context);
    int status = store && X509_STORE_add_cert(store, certificate);
    X509_free(certificate);
    if (status != 1) {
        set_openssl_error(session, 1, "OpenSSL could not add custom trust root");
        return -1;
    }
    return 0;
}

int __koral_tls_session_add_alpn(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    if (!session || length == 0 || length > 255) {
        if (session) {
            snprintf(
                session->error_detail,
                sizeof(session->error_detail),
                "ALPN protocol must contain 1..255 bytes"
            );
            session->error_kind = 4;
        }
        return -1;
    }
    if (session->alpn_length + length + 1 > 65535) {
        session->error_kind = 4;
        snprintf(session->error_detail, sizeof(session->error_detail), "ALPN list is too long");
        return -1;
    }
    uint8_t *replacement = realloc(
        session->alpn,
        session->alpn_length + length + 1
    );
    if (!replacement) {
        set_openssl_error(session, 7, "out of memory");
        return -1;
    }
    session->alpn = replacement;
    session->alpn[session->alpn_length++] = (uint8_t)length;
    memcpy(session->alpn + session->alpn_length, bytes, length);
    session->alpn_length += length;
    return 0;
}

int __koral_tls_session_handshake(koral_tls_session *session) {
    if (!session) {
        return -1;
    }
    if (!session->configured) {
        if (session->alpn_length > 0 &&
            SSL_set_alpn_protos(
                session->ssl,
                session->alpn,
                (unsigned int)session->alpn_length
            ) != 0) {
            set_openssl_error(session, 0, "OpenSSL could not configure ALPN");
            return -1;
        }
        session->configured = 1;
    }
    int status = SSL_do_handshake(session->ssl);
    if (status == 1) {
        return 1;
    }
    int error = SSL_get_error(session->ssl, status);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
        return 0;
    }
    long verify = SSL_get_verify_result(session->ssl);
    if (verify != X509_V_OK) {
        session->error_kind =
            verify == X509_V_ERR_HOSTNAME_MISMATCH ? 2 : 1;
        snprintf(
            session->error_detail,
            sizeof(session->error_detail),
            "certificate verification failed: %s",
            X509_verify_cert_error_string(verify)
        );
        ERR_clear_error();
        return -1;
    }
    set_openssl_error(session, 0, "TLS handshake failed");
    return -1;
}

int __koral_tls_session_input(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    if (!session || !session->ssl) {
        return -1;
    }
    BIO *bio = SSL_get_rbio(session->ssl);
    return bio && BIO_write(bio, bytes, (int)length) == (int)length ? 0 : -1;
}

int __koral_tls_session_output(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    if (!session || !session->ssl) {
        return -1;
    }
    BIO *bio = SSL_get_wbio(session->ssl);
    int count = bio ? BIO_read(bio, out, (int)capacity) : -1;
    if (count < 0) {
        *out_length = 0;
        return 0;
    }
    *out_length = (size_t)count;
    return 0;
}

int __koral_tls_session_read(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    int count = SSL_read(session->ssl, out, (int)capacity);
    *out_length = count > 0 ? (size_t)count : 0;
    if (count > 0) {
        return 1;
    }
    int error = SSL_get_error(session->ssl, count);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
        return 0;
    }
    if (error == SSL_ERROR_ZERO_RETURN) {
        return 2;
    }
    set_openssl_error(session, 3, "TLS read failed");
    return -1;
}

int __koral_tls_session_write(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length,
    size_t *out_length
) {
    int count = SSL_write(session->ssl, bytes, (int)length);
    *out_length = count > 0 ? (size_t)count : 0;
    if (count > 0) {
        return 1;
    }
    int error = SSL_get_error(session->ssl, count);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
        return 0;
    }
    set_openssl_error(session, 3, "TLS write failed");
    return -1;
}

int __koral_tls_session_close_notify(koral_tls_session *session) {
    if (!session) {
        return -1;
    }
    if (session->closed) {
        return 1;
    }
    int result = SSL_shutdown(session->ssl);
    if (result >= 0) {
        session->closed = 1;
        return 1;
    }
    int error = SSL_get_error(session->ssl, result);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
        return 0;
    }
    set_openssl_error(session, 3, "TLS close_notify failed");
    return -1;
}

int __koral_tls_session_alpn(
    koral_tls_session *session,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    if (!session) {
        return -1;
    }
    const unsigned char *selected = NULL;
    unsigned int length = 0;
    SSL_get0_alpn_selected(session->ssl, &selected, &length);
    *out_length = 0;
    if (length == 0) {
        return 0;
    }
    if (length > capacity) {
        set_openssl_error(session, 3, "TLS ALPN output buffer is too small");
        return -1;
    }
    memcpy(out, selected, length);
    *out_length = length;
    return 0;
}

int __koral_tls_session_peer_count(koral_tls_session *session) {
    if (!session || !session->ssl) {
        return -1;
    }
    STACK_OF(X509) *certificates = SSL_get_peer_cert_chain(session->ssl);
    if (!certificates || sk_X509_num(certificates) == 0) {
        set_openssl_error(session, 1, "OpenSSL did not provide a TLS peer chain");
        return -1;
    }
    return sk_X509_num(certificates);
}

int __koral_tls_session_peer_der(
    koral_tls_session *session,
    int index,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    STACK_OF(X509) *certificates = SSL_get_peer_cert_chain(session->ssl);
    if (!certificates || index < 0 || index >= sk_X509_num(certificates)) {
        set_openssl_error(session, 1, "OpenSSL returned an invalid TLS peer certificate index");
        return -1;
    }
    X509 *certificate = sk_X509_value(certificates, index);
    int required = i2d_X509(certificate, NULL);
    if (required < 0 || (size_t)required > capacity) {
        set_openssl_error(
            session,
            1,
            required > 0
                ? "TLS peer certificate output buffer is too small"
                : "OpenSSL could not encode the TLS peer certificate"
        );
        return -1;
    }
    unsigned char *cursor = out;
    int encoded = i2d_X509(certificate, &cursor);
    if (encoded < 0) {
        set_openssl_error(session, 1, "OpenSSL could not encode the TLS peer certificate");
        return -1;
    }
    *out_length = (size_t)encoded;
    return 0;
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
    SSL_free(session->ssl);
    BIO_free(session->input);
    BIO_free(session->output);
    SSL_CTX_free(session->context);
    free(session->alpn);
    free(session);
}
