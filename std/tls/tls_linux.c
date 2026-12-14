#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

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
    int server;
    uint64_t cache_id;
    uint64_t cache_generation;
    size_t cache_capacity;
    char *server_name;
    SHA256_CTX config_digest;
    int config_digest_initialized;
} koral_tls_session;

static _Thread_local char koral_tls_global_error[512];
static _Atomic uint64_t koral_tls_next_cache_id = 1;
static pthread_mutex_t koral_tls_cache_mutex = PTHREAD_MUTEX_INITIALIZER;

typedef struct koral_tls_cached_session {
    uint64_t cache_id;
    char *server_name;
    SSL_SESSION *session;
} koral_tls_cached_session;

static koral_tls_cached_session *koral_tls_cache;
static size_t koral_tls_cache_length;
typedef struct koral_tls_cache_state {
    uint64_t cache_id;
    uint64_t generation;
} koral_tls_cache_state;
static koral_tls_cache_state *koral_tls_cache_states;
static size_t koral_tls_cache_state_length;
static pthread_once_t koral_tls_ticket_once = PTHREAD_ONCE_INIT;
static unsigned char koral_tls_ticket_key[48];
static int koral_tls_ticket_key_valid;
static const unsigned char koral_tls_session_id_context[] = "koral-tls-server";

void __koral_tls_session_free(koral_tls_session *session);
static int cache_new_session(SSL *ssl, SSL_SESSION *new_session);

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

static void hash_config(koral_tls_session *session, const uint8_t *bytes, size_t length) {
    if (!session->config_digest_initialized) {
        if (SHA256_Init(&session->config_digest) != 1) return;
        session->config_digest_initialized = 1;
    }
    SHA256_Update(&session->config_digest, bytes, length);
}

static char *session_cache_key(koral_tls_session *session) {
    SHA256_CTX digest;
    unsigned char value[SHA256_DIGEST_LENGTH];
    if (session->config_digest_initialized) {
        digest = session->config_digest;
    } else {
        SHA256_Init(&digest);
    }
    SHA256_Final(value, &digest);
    size_t capacity = strlen(session->server_name) + SHA256_DIGEST_LENGTH * 2 + 2;
    char *key = malloc(capacity);
    if (!key) return NULL;
    for (size_t index = 0; index < SHA256_DIGEST_LENGTH; ++index) {
        snprintf(key + index * 2, 3, "%02x", value[index]);
    }
    key[SHA256_DIGEST_LENGTH * 2] = ':';
    memcpy(
        key + SHA256_DIGEST_LENGTH * 2 + 1,
        session->server_name,
        strlen(session->server_name) + 1
    );
    return key;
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

static void initialize_ticket_key(void) {
    koral_tls_ticket_key_valid =
        RAND_bytes(koral_tls_ticket_key, sizeof(koral_tls_ticket_key)) == 1;
    if (!koral_tls_ticket_key_valid) {
        memset(koral_tls_ticket_key, 0, sizeof(koral_tls_ticket_key));
    }
}

static int ticket_key_callback(
    SSL *ssl,
    unsigned char key_name[16],
    unsigned char *iv,
    EVP_CIPHER_CTX *cipher,
    HMAC_CTX *hmac,
    int encrypt
) {
    (void)ssl;
    pthread_once(&koral_tls_ticket_once, initialize_ticket_key);
    if (!koral_tls_ticket_key_valid) return -1;
    if (encrypt) {
        memcpy(key_name, koral_tls_ticket_key, 16);
        if (RAND_bytes(iv, EVP_MAX_IV_LENGTH) != 1) return -1;
        if (EVP_EncryptInit_ex(
                cipher, EVP_aes_128_cbc(), NULL,
                koral_tls_ticket_key + 32, iv
            ) != 1) return -1;
        if (HMAC_Init_ex(
                hmac, koral_tls_ticket_key + 16, 16, EVP_sha256(), NULL
            ) != 1) return -1;
        return 1;
    }
    if (CRYPTO_memcmp(key_name, koral_tls_ticket_key, 16) != 0) return 0;
    if (EVP_DecryptInit_ex(
            cipher, EVP_aes_128_cbc(), NULL,
            koral_tls_ticket_key + 32, iv
        ) != 1) return -1;
    if (HMAC_Init_ex(
            hmac, koral_tls_ticket_key + 16, 16, EVP_sha256(), NULL
        ) != 1) return -1;
    return 1;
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

int __koral_tls_private_key_to_der(
    const uint8_t *bytes,
    size_t length,
    int32_t encoding,
    uint8_t *out,
    size_t out_capacity,
    size_t *out_length
) {
    BIO *bio = BIO_new_mem_buf(bytes, (int)length);
    EVP_PKEY *key = NULL;
    if (bio) {
        if (encoding == 1) {
            key = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
        } else if (encoding == 0) {
            const unsigned char *cursor = bytes;
            key = d2i_AutoPrivateKey(NULL, &cursor, (long)length);
        }
        BIO_free(bio);
    }
    if (!key) {
        set_openssl_error(NULL, 1, "OpenSSL rejected private key");
        return -1;
    }
    PKCS8_PRIV_KEY_INFO *p8 = EVP_PKEY2PKCS8(key);
    int required = p8 ? i2d_PKCS8_PRIV_KEY_INFO(p8, NULL) : -1;
    if (required <= 0 || (size_t)required > out_capacity) {
        *out_length = required > 0 ? (size_t)required : 0;
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error),
            "private-key output buffer too small");
        PKCS8_PRIV_KEY_INFO_free(p8);
        EVP_PKEY_free(key);
        return -1;
    }
    unsigned char *cursor = out;
    int encoded = i2d_PKCS8_PRIV_KEY_INFO(p8, &cursor);
    PKCS8_PRIV_KEY_INFO_free(p8);
    EVP_PKEY_free(key);
    if (encoded < 0) {
        set_openssl_error(NULL, 1, "OpenSSL could not encode private key");
        return -1;
    }
    *out_length = (size_t)encoded;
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
    if (password && memchr(password, 0, password_length)) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error),
            "private-key password contains an embedded NUL");
        return -1;
    }
    char *terminated = malloc(password_length + 1);
    if (!terminated) return -1;
    if (password_length) memcpy(terminated, password, password_length);
    terminated[password_length] = '\0';
    BIO *bio = BIO_new_mem_buf(bytes, (int)length);
    EVP_PKEY *key = bio
        ? PEM_read_bio_PrivateKey(bio, NULL, NULL, terminated)
        : NULL;
    BIO_free(bio);
    free(terminated);
    if (!key) {
        set_openssl_error(NULL, 1, "OpenSSL rejected password-protected private key");
        return -1;
    }
    PKCS8_PRIV_KEY_INFO *p8 = EVP_PKEY2PKCS8(key);
    int required = p8 ? i2d_PKCS8_PRIV_KEY_INFO(p8, NULL) : -1;
    if (required <= 0 || (size_t)required > out_capacity) {
        *out_length = required > 0 ? (size_t)required : 0;
        PKCS8_PRIV_KEY_INFO_free(p8);
        EVP_PKEY_free(key);
        return -1;
    }
    unsigned char *cursor = out;
    int encoded = i2d_PKCS8_PRIV_KEY_INFO(p8, &cursor);
    PKCS8_PRIV_KEY_INFO_free(p8);
    EVP_PKEY_free(key);
    if (encoded < 0) return -1;
    *out_length = (size_t)encoded;
    return 0;
}

uint64_t __koral_tls_session_cache_new(void) {
    uint64_t cache_id = atomic_fetch_add_explicit(
        &koral_tls_next_cache_id, 1, memory_order_relaxed);
    pthread_mutex_lock(&koral_tls_cache_mutex);
    koral_tls_cache_state *expanded = realloc(
        koral_tls_cache_states,
        (koral_tls_cache_state_length + 1) * sizeof(*expanded)
    );
    if (!expanded) {
        pthread_mutex_unlock(&koral_tls_cache_mutex);
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "out of memory creating TLS session cache"
        );
        return 0;
    }
    koral_tls_cache_states = expanded;
    koral_tls_cache_states[koral_tls_cache_state_length].cache_id = cache_id;
    koral_tls_cache_states[koral_tls_cache_state_length].generation = 1;
    ++koral_tls_cache_state_length;
    pthread_mutex_unlock(&koral_tls_cache_mutex);
    return cache_id;
}

int __koral_tls_session_cache_count(uint64_t cache_id) {
    int result = 0;
    time_t now = time(NULL);
    pthread_mutex_lock(&koral_tls_cache_mutex);
    for (size_t index = 0; index < koral_tls_cache_length; ++index) {
        SSL_SESSION *session = koral_tls_cache[index].session;
        if (koral_tls_cache[index].cache_id == cache_id &&
            SSL_SESSION_is_resumable(session) &&
            now <= SSL_SESSION_get_time(session) + SSL_SESSION_get_timeout(session)) {
            ++result;
        }
    }
    pthread_mutex_unlock(&koral_tls_cache_mutex);
    return result;
}

int __koral_tls_session_cache_clear(uint64_t cache_id) {
    pthread_mutex_lock(&koral_tls_cache_mutex);
    size_t index = 0;
    while (index < koral_tls_cache_length) {
        if (koral_tls_cache[index].cache_id != cache_id) {
            ++index;
            continue;
        }
        SSL_SESSION_free(koral_tls_cache[index].session);
        free(koral_tls_cache[index].server_name);
        memmove(
            &koral_tls_cache[index],
            &koral_tls_cache[index + 1],
            (koral_tls_cache_length - index - 1) * sizeof(*koral_tls_cache)
        );
        --koral_tls_cache_length;
    }
    for (size_t state_index = 0;
         state_index < koral_tls_cache_state_length;
         ++state_index) {
        if (koral_tls_cache_states[state_index].cache_id == cache_id) {
            ++koral_tls_cache_states[state_index].generation;
            break;
        }
    }
    pthread_mutex_unlock(&koral_tls_cache_mutex);
    return 0;
}

int __koral_tls_session_cache_free(uint64_t cache_id) {
    pthread_mutex_lock(&koral_tls_cache_mutex);
    size_t index = 0;
    while (index < koral_tls_cache_length) {
        if (koral_tls_cache[index].cache_id != cache_id) {
            ++index;
            continue;
        }
        SSL_SESSION_free(koral_tls_cache[index].session);
        free(koral_tls_cache[index].server_name);
        memmove(
            &koral_tls_cache[index],
            &koral_tls_cache[index + 1],
            (koral_tls_cache_length - index - 1) * sizeof(*koral_tls_cache)
        );
        --koral_tls_cache_length;
    }
    for (size_t state_index = 0;
         state_index < koral_tls_cache_state_length;
         ++state_index) {
        if (koral_tls_cache_states[state_index].cache_id == cache_id) {
            memmove(
                &koral_tls_cache_states[state_index],
                &koral_tls_cache_states[state_index + 1],
                (koral_tls_cache_state_length - state_index - 1) *
                    sizeof(*koral_tls_cache_states)
            );
            --koral_tls_cache_state_length;
            break;
        }
    }
    pthread_mutex_unlock(&koral_tls_cache_mutex);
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

static int finish_session(koral_tls_session *session) {
    session->ssl = SSL_new(session->context);
    session->input = BIO_new(BIO_s_mem());
    session->output = BIO_new(BIO_s_mem());
    if (!session->ssl || !session->input || !session->output) {
        set_openssl_error(session, 6, "OpenSSL could not allocate TLS session");
        return 0;
    }
    SSL_set_bio(session->ssl, session->input, session->output);
    session->input = NULL;
    session->output = NULL;
    if (session->server) {
        SSL_set_accept_state(session->ssl);
    } else {
        SSL_set_connect_state(session->ssl);
    }
    return 1;
}

static koral_tls_session *new_tls_session(int server) {
    koral_tls_session *session = calloc(1, sizeof(*session));
    if (!session) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error), "out of memory");
        return NULL;
    }
    session->server = server;
    session->context = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
    if (!session->context) {
        set_openssl_error(
            NULL, 0,
            server ? "OpenSSL could not create server context"
                   : "OpenSSL could not create client context"
        );
        free(session);
        return NULL;
    }
    SSL_CTX_set_min_proto_version(session->context, TLS1_2_VERSION);
    if (!server) {
        SSL_CTX_set_session_cache_mode(session->context, SSL_SESS_CACHE_CLIENT);
    }
    if (server) {
        SSL_CTX_set_session_id_context(
            session->context,
            koral_tls_session_id_context,
            (unsigned int)(sizeof(koral_tls_session_id_context) - 1)
        );
        SSL_CTX_set_tlsext_ticket_key_cb(session->context, ticket_key_callback);
        SSL_CTX_set_session_cache_mode(
            session->context, SSL_SESS_CACHE_SERVER | SSL_SESS_CACHE_NO_INTERNAL
        );
    }
    return session;
}

koral_tls_session *__koral_tls_session_new(
    const uint8_t *server_name,
    size_t server_name_length,
    uint64_t cache_id,
    size_t cache_capacity
) {
    if (server_name_length >= 65536) {
        snprintf(
            koral_tls_global_error,
            sizeof(koral_tls_global_error),
            "TLS server name is too long"
        );
        return NULL;
    }
    koral_tls_session *session = new_tls_session(0);
    if (!session) {
        return NULL;
    }
    SSL_CTX_set_verify(session->context, SSL_VERIFY_PEER, NULL);
    if (SSL_CTX_set_default_verify_paths(session->context) != 1) {
        set_openssl_error(NULL, 1, "OpenSSL could not load system trust roots");
        SSL_CTX_free(session->context);
        free(session);
        return NULL;
    }
    if (!finish_session(session)) {
        __koral_tls_session_free(session);
        return NULL;
    }
    if (cache_id) {
        pthread_mutex_lock(&koral_tls_cache_mutex);
        for (size_t state_index = 0;
             state_index < koral_tls_cache_state_length;
             ++state_index) {
            if (koral_tls_cache_states[state_index].cache_id == cache_id) {
                session->cache_id = cache_id;
                session->cache_generation =
                    koral_tls_cache_states[state_index].generation;
                session->cache_capacity = cache_capacity;
                break;
            }
        }
        pthread_mutex_unlock(&koral_tls_cache_mutex);
    }
    session->server_name = malloc(server_name_length + 1);
    if (!session->server_name) {
        snprintf(koral_tls_global_error, sizeof(koral_tls_global_error), "out of memory");
        __koral_tls_session_free(session);
        return NULL;
    }
    memcpy(session->server_name, server_name, server_name_length);
    session->server_name[server_name_length] = '\0';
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
    if (session->cache_id) {
        SSL_CTX_sess_set_new_cb(session->context, cache_new_session);
        SSL_set_app_data(session->ssl, session);
    }
    return session;
}

koral_tls_session *__koral_tls_server_session_new(void) {
    koral_tls_session *session = new_tls_session(1);
    if (!session) {
        return NULL;
    }
    if (!finish_session(session)) {
        __koral_tls_session_free(session);
        return NULL;
    }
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
    hash_config(session, bytes, length);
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
    hash_config(session, bytes, length);
    return 0;
}

int __koral_tls_session_set_identity(
    koral_tls_session *session,
    const uint8_t *certificate_bytes,
    size_t certificate_length,
    const uint8_t *key_bytes,
    size_t key_length
) {
    if (!session || !session->ssl) {
        return -1;
    }

    X509 *certificate = certificate_from_bytes(certificate_bytes, certificate_length);
    const unsigned char *key_cursor = key_bytes;
    EVP_PKEY *key = d2i_AutoPrivateKey(NULL, &key_cursor, (long)key_length);
    if (!certificate || !key) {
        X509_free(certificate);
        EVP_PKEY_free(key);
        set_openssl_error(session, 1, "OpenSSL rejected TLS identity");
        return -1;
    }
    int status = SSL_use_certificate(session->ssl, certificate);
    status = status == 1 ? SSL_use_PrivateKey(session->ssl, key) : 0;
    status = status == 1 ? SSL_check_private_key(session->ssl) : 0;
    X509_free(certificate);
    EVP_PKEY_free(key);
    if (status != 1) {
        set_openssl_error(session, 1, "TLS certificate and private key do not match");
        return -1;
    }
    hash_config(session, certificate_bytes, certificate_length);
    hash_config(session, key_bytes, key_length);
    return 0;
}

int __koral_tls_identity_validate(
    const uint8_t *certificate_bytes,
    size_t certificate_length,
    const uint8_t *key_bytes,
    size_t key_length
) {
    X509 *certificate = certificate_from_bytes(certificate_bytes, certificate_length);
    const unsigned char *key_cursor = key_bytes;
    EVP_PKEY *key = d2i_AutoPrivateKey(NULL, &key_cursor, (long)key_length);
    int matches = certificate && key && X509_check_private_key(certificate, key) == 1;
    X509_free(certificate);
    EVP_PKEY_free(key);
    if (!matches) {
        set_openssl_error(NULL, 1, "TLS certificate and private key do not match");
        return -1;
    }
    return 0;
}

int __koral_tls_session_add_identity_chain_certificate(
    koral_tls_session *session,
    const uint8_t *bytes,
    size_t length
) {
    X509 *certificate = session ? certificate_from_bytes(bytes, length) : NULL;
    if (!certificate) {
        set_openssl_error(session, 1, "OpenSSL rejected TLS chain certificate");
        return -1;
    }
    int status = SSL_add1_chain_cert(session->ssl, certificate);
    X509_free(certificate);
    if (status != 1) {
        set_openssl_error(session, 1, "OpenSSL could not add TLS chain certificate");
        return -1;
    }
    hash_config(session, bytes, length);
    return 0;
}

int __koral_tls_session_set_client_auth(
    koral_tls_session *session,
    int32_t mode,
    int32_t system_roots
) {
    if (!session || !session->server || !session->context || mode < 0 || mode > 2) {
        return -1;
    }

    int verify = mode == 0 ? SSL_VERIFY_NONE :
        mode == 1 ? SSL_VERIFY_PEER :
                    SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
    SSL_set_verify(session->ssl, verify, NULL);
    if (mode != 0 && system_roots &&
        SSL_CTX_set_default_verify_paths(session->context) != 1) {
        set_openssl_error(session, 1, "OpenSSL could not load client trust roots");
        return -1;
    }
    return 0;
}

int __koral_tls_session_set_server_tickets(koral_tls_session *session, int32_t enabled) {
    if (!session || !session->server) return -1;
    if (!enabled) {
        SSL_CTX_set_options(session->context, SSL_OP_NO_TICKET);
        SSL_CTX_set_num_tickets(session->context, 0);
    } else {
        SSL_CTX_clear_options(session->context, SSL_OP_NO_TICKET);
        SSL_CTX_set_num_tickets(session->context, 2);
    }
    return 0;
}

static int select_alpn(
    SSL *ssl,
    const unsigned char **out,
    unsigned char *out_length,
    const unsigned char *in,
    unsigned int in_length,
    void *argument
) {
    koral_tls_session *session = argument;
    (void)ssl;
    for (size_t server_offset = 0; server_offset < session->alpn_length;) {
        unsigned int server_length = session->alpn[server_offset++];
        for (unsigned int client_offset = 0; client_offset < in_length;) {
            unsigned int client_length = in[client_offset++];
            if (server_length == client_length &&
                memcmp(
                    session->alpn + server_offset,
                    in + client_offset,
                    client_length
                ) == 0) {
                *out = session->alpn + server_offset;
                *out_length = (unsigned char)server_length;
                return SSL_TLSEXT_ERR_OK;
            }
            client_offset += client_length;
        }
        server_offset += server_length;
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

static SSL_SESSION *load_cached_session(koral_tls_session *session) {
    if (!session->cache_id || !session->server_name) {
        return NULL;
    }
    SSL_SESSION *found = NULL;
    pthread_mutex_lock(&koral_tls_cache_mutex);
    int generation_matches = 0;
    for (size_t state_index = 0;
         state_index < koral_tls_cache_state_length;
         ++state_index) {
        if (koral_tls_cache_states[state_index].cache_id == session->cache_id &&
            koral_tls_cache_states[state_index].generation ==
                session->cache_generation) {
            generation_matches = 1;
            break;
        }
    }
    if (!generation_matches) {
        pthread_mutex_unlock(&koral_tls_cache_mutex);
        return NULL;
    }
    for (size_t index = 0; index < koral_tls_cache_length; ++index) {
        koral_tls_cached_session *entry = &koral_tls_cache[index];
        char *cache_key = session_cache_key(session);
        if (!cache_key) {
            pthread_mutex_unlock(&koral_tls_cache_mutex);
            return NULL;
        }
        if (entry->cache_id == session->cache_id &&
            strcmp(entry->server_name, cache_key) == 0) {
            found = SSL_SESSION_dup(entry->session);
            free(cache_key);
            break;
        }
        free(cache_key);
    }
    pthread_mutex_unlock(&koral_tls_cache_mutex);
    return found;
}

static void store_cached_session(koral_tls_session *owner, SSL_SESSION *cached) {
    if (!owner->cache_id || !owner->server_name || !owner->cache_capacity ||
        !cached || !SSL_SESSION_is_resumable(cached)) {
        return;
    }
    SSL_SESSION *replacement_session = SSL_SESSION_dup(cached);
    if (!replacement_session) {
        return;
    }
    pthread_mutex_lock(&koral_tls_cache_mutex);
    int generation_matches = 0;
    for (size_t state_index = 0;
         state_index < koral_tls_cache_state_length;
         ++state_index) {
        if (koral_tls_cache_states[state_index].cache_id == owner->cache_id &&
            koral_tls_cache_states[state_index].generation ==
                owner->cache_generation) {
            generation_matches = 1;
            break;
        }
    }
    if (!generation_matches) {
        pthread_mutex_unlock(&koral_tls_cache_mutex);
        SSL_SESSION_free(replacement_session);
        return;
    }
    char *cache_key = session_cache_key(owner);
    if (!cache_key) {
        pthread_mutex_unlock(&koral_tls_cache_mutex);
        SSL_SESSION_free(replacement_session);
        return;
    }
    size_t count = 0;
    ssize_t replace = -1;
    for (size_t index = 0; index < koral_tls_cache_length; ++index) {
        koral_tls_cached_session *entry = &koral_tls_cache[index];
        if (entry->cache_id == owner->cache_id) {
            ++count;
            if (strcmp(entry->server_name, cache_key) == 0) {
                replace = (ssize_t)index;
            }
        }
    }
    if (replace < 0) {
        while (count >= owner->cache_capacity && koral_tls_cache_length > 0) {
            size_t victim = 0;
            while (victim < koral_tls_cache_length &&
                   koral_tls_cache[victim].cache_id != owner->cache_id) {
                ++victim;
            }
            if (victim == koral_tls_cache_length) {
                break;
            }
            SSL_SESSION_free(koral_tls_cache[victim].session);
            free(koral_tls_cache[victim].server_name);
            memmove(
                &koral_tls_cache[victim],
                &koral_tls_cache[victim + 1],
                (koral_tls_cache_length - victim - 1) * sizeof(*koral_tls_cache)
            );
            --koral_tls_cache_length;
            --count;
        }
        koral_tls_cached_session *expanded = realloc(
            koral_tls_cache, (koral_tls_cache_length + 1) * sizeof(*expanded));
        if (!expanded) {
            SSL_SESSION_free(replacement_session);
            free(cache_key);
            pthread_mutex_unlock(&koral_tls_cache_mutex);
            return;
        }
        koral_tls_cache = expanded;
        replace = (ssize_t)koral_tls_cache_length++;
        koral_tls_cache[replace].cache_id = owner->cache_id;
        koral_tls_cache[replace].server_name = cache_key;
        cache_key = NULL;
        if (!koral_tls_cache[replace].server_name) {
            --koral_tls_cache_length;
            SSL_SESSION_free(replacement_session);
            free(cache_key);
            pthread_mutex_unlock(&koral_tls_cache_mutex);
            return;
        }
        koral_tls_cache[replace].session = NULL;
    }
    SSL_SESSION_free(koral_tls_cache[replace].session);
    koral_tls_cache[replace].session = replacement_session;
    free(cache_key);
    pthread_mutex_unlock(&koral_tls_cache_mutex);
}

static int cache_new_session(SSL *ssl, SSL_SESSION *new_session) {
    koral_tls_session *session = SSL_get_app_data(ssl);
    if (session) {
        store_cached_session(session, new_session);
    }
    return 0;
}

int __koral_tls_session_handshake(koral_tls_session *session) {
    if (!session) {
        return -1;
    }
    if (!session->configured) {
        if (session->server) {
            if (session->alpn_length > 0) {
                SSL_CTX_set_alpn_select_cb(session->context, select_alpn, session);
            }
        } else if (!session->server && session->alpn_length > 0 &&
                   SSL_set_alpn_protos(
                       session->ssl, session->alpn, (unsigned int)session->alpn_length
                   ) != 0) {
            set_openssl_error(session, 0, "OpenSSL could not configure ALPN");
            return -1;
        }
        if (!session->server && session->cache_id) {
            SSL_SESSION *cached = load_cached_session(session);
            if (cached) {
                SSL_set_session(session->ssl, cached);
                SSL_SESSION_free(cached);
            }
        }
        session->configured = 1;
    }
    int status = SSL_do_handshake(session->ssl);
    if (status == 1) {
        SSL_SESSION *completed = SSL_get1_session(session->ssl);
        if (completed) {
            store_cached_session(session, completed);
            SSL_SESSION_free(completed);
        }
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
    if (certificates) {
        return sk_X509_num(certificates);
    }
    X509 *peer = SSL_get1_peer_certificate(session->ssl);
    if (!peer) {
        return 0;
    }
    X509_free(peer);
    return 1;
}

int __koral_tls_session_reused(koral_tls_session *session) {
    return session && session->ssl ? SSL_session_reused(session->ssl) != 0 : 0;
}

int __koral_tls_session_peer_der(
    koral_tls_session *session,
    int index,
    uint8_t *out,
    size_t capacity,
    size_t *out_length
) {
    STACK_OF(X509) *certificates = SSL_get_peer_cert_chain(session->ssl);
    X509 *peer = NULL;
    X509 *certificate = NULL;
    if (certificates && index >= 0 && index < sk_X509_num(certificates)) {
        certificate = sk_X509_value(certificates, index);
    } else if (index == 0) {
        peer = SSL_get1_peer_certificate(session->ssl);
        certificate = peer;
    }
    if (!certificate) {
        set_openssl_error(session, 1, "OpenSSL returned an invalid TLS peer certificate index");
        return -1;
    }
    int required = i2d_X509(certificate, NULL);
    if (required < 0 || (size_t)required > capacity) {
        X509_free(peer);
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
    X509_free(peer);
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
    free(session->server_name);
    free(session);
}
