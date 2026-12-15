#pragma once
#include "platform/platform_macro.h"

// This private adapter follows the native 1.3 versus 2+ API split. No OpenSSL
// objects or semantics are emulated here.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/logging.h"
#include "tls/features.h"
#include "tls/read_pem.h"
#include "tls/tls_peer_policy.h"

#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
#include <polarssl/ctr_drbg.h>
#include <polarssl/entropy.h>
#include <polarssl/error.h>
#include <polarssl/net.h>
#include <polarssl/oid.h>
#include <polarssl/pk.h>
#include <polarssl/ssl.h>
#if defined(POLARSSL_THREADING_C)
#include <polarssl/threading.h>
#endif
#include <polarssl/version.h>
#include <polarssl/x509_crt.h>
#define REMOTE_TLS_NATIVE(name) name
#define REMOTE_TLS_CONST(name) POLARSSL_##name
#else
#include <mbedtls/version.h>
// 3.0.0 made X.509 parsing results private before accessor APIs existed;
// 3.1.0 declared those fields public again. Keep the field names below usable
// for the one affected release.
#if MBEDTLS_VERSION_NUMBER >= 0x03000000 && MBEDTLS_VERSION_NUMBER < 0x03010000
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#endif
// 2.3.0 uses mbedtls_time_t in ssl.h without including its definition.
#include <mbedtls/platform.h>
#if MBEDTLS_VERSION_NUMBER < 0x04000000
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#endif
#include <mbedtls/error.h>
#include <mbedtls/oid.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/threading.h>
#include <mbedtls/x509_crt.h>
#if defined(MBEDTLS_USE_PSA_CRYPTO) || defined(MBEDTLS_SSL_PROTO_TLS1_3)                           \
    || MBEDTLS_VERSION_NUMBER >= 0x04000000
#include <psa/crypto.h>
#endif
#define REMOTE_TLS_NATIVE(name) mbedtls_##name
#define REMOTE_TLS_CONST(name) MBEDTLS_##name
#endif

namespace tls_native {

// The prepared Windows provider uses a CRITICAL_SECTION ALT type, avoiding a
// pthread dependency and APIs newer than the daemon's Win32 platform floor.
#if defined(REMOTE_EXEC_CPP_PLATFORM_WIN32) && defined(REMOTE_EXEC_CPP_TLS_THREADING_ALT_WIN32)
inline int mutex_lock(REMOTE_TLS_NATIVE(threading_mutex_t) * mutex) {
    if (!mutex || !mutex->is_valid)
        return REMOTE_TLS_CONST(ERR_THREADING_BAD_INPUT_DATA);
    EnterCriticalSection(&mutex->mutex);
    return 0;
}
inline int mutex_unlock(REMOTE_TLS_NATIVE(threading_mutex_t) * mutex) {
    if (!mutex || !mutex->is_valid)
        return REMOTE_TLS_CONST(ERR_THREADING_BAD_INPUT_DATA);
    LeaveCriticalSection(&mutex->mutex);
    return 0;
}
#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
inline int mutex_init(threading_mutex_t* mutex) {
    if (!mutex)
        return POLARSSL_ERR_THREADING_BAD_INPUT_DATA;
    InitializeCriticalSection(&mutex->mutex);
    mutex->is_valid = 1;
    return 0;
}
inline int mutex_free(threading_mutex_t* mutex) {
    if (!mutex || !mutex->is_valid)
        return POLARSSL_ERR_THREADING_BAD_INPUT_DATA;
    DeleteCriticalSection(&mutex->mutex);
    mutex->is_valid = 0;
    return 0;
}
#else
inline void mutex_init(mbedtls_threading_mutex_t* mutex) {
    if (mutex) {
        InitializeCriticalSection(&mutex->mutex);
        mutex->is_valid = 1;
    }
}
inline void mutex_free(mbedtls_threading_mutex_t* mutex) {
    if (mutex && mutex->is_valid) {
        DeleteCriticalSection(&mutex->mutex);
        mutex->is_valid = 0;
    }
}
#endif
inline void initialize_threading() {
    static const bool initialized = []() {
#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
        if (threading_set_alt(mutex_init, mutex_free, mutex_lock, mutex_unlock) != 0)
            throw std::runtime_error("initializing TLS native threading failed");
#else
        mbedtls_threading_set_alt(mutex_init, mutex_free, mutex_lock, mutex_unlock);
#endif
        return true;
    }();
    (void)initialized;
}
#else
inline void initialize_threading() {
}
#endif

inline void initialize_crypto() {
    initialize_threading();
#if !defined(REMOTE_EXEC_CPP_HAS_POLARSSL)                                                         \
    && (defined(MBEDTLS_USE_PSA_CRYPTO) || defined(MBEDTLS_SSL_PROTO_TLS1_3)                       \
        || MBEDTLS_VERSION_NUMBER >= 0x04000000)
    // Initialization is process-wide; connection failures never shut down the
    // shared crypto subsystem while another I/O shard is using it.
    static const bool initialized = []() {
        if (psa_crypto_init() != PSA_SUCCESS)
            throw std::runtime_error("initializing TLS PSA crypto failed");
        return true;
    }();
    (void)initialized; // A failed initialization may be retried by the next context.
#endif
}

#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
const int want_read = POLARSSL_ERR_NET_WANT_READ;
const int want_write = POLARSSL_ERR_NET_WANT_WRITE;
#else
const int want_read = MBEDTLS_ERR_SSL_WANT_READ;
const int want_write = MBEDTLS_ERR_SSL_WANT_WRITE;
#endif
inline bool retry(int result) {
    // Only transport readiness can suspend this adapter. Sessions below disable
    // renegotiation and 0-RTT; ticket notifications are consumed below. No async
    // key callbacks or finite ECP max-ops budget are installed, so those returns do not
    // require a second continuation mechanism here.
    return result == want_read || result == want_write;
}
inline bool needs_write(int result) {
    return result == want_write;
}
inline bool eof(int result) {
    return result == 0 || result == REMOTE_TLS_CONST(ERR_SSL_PEER_CLOSE_NOTIFY)
           || result == REMOTE_TLS_CONST(ERR_SSL_CONN_EOF);
}
inline std::string error_string(const std::string& operation, int result) {
    char text[256] = {};
#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
    polarssl_strerror(result, text, sizeof(text));
#else
    mbedtls_strerror(result, text, sizeof(text));
#endif
    return operation + ": " + text + " (" + std::to_string(result) + ")";
}
inline void check(int result, const char* operation) {
    if (result != 0)
        throw std::runtime_error(error_string(operation, result));
}

class Random {
public:
    Random() {
        initialize_crypto();
#if defined(REMOTE_EXEC_CPP_HAS_POLARSSL) || MBEDTLS_VERSION_NUMBER < 0x04000000
        REMOTE_TLS_NATIVE(entropy_init)(&entropy_);
#ifndef REMOTE_EXEC_CPP_HAS_POLARSSL
        REMOTE_TLS_NATIVE(ctr_drbg_init)(&random_);
#endif
        const unsigned char personalization[] = "remote-exec TLS session";
#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
        const int result = ctr_drbg_init(
            &random_,
            entropy_func,
            &entropy_,
            personalization,
            sizeof(personalization) - 1U
        );
#else
        const int result = mbedtls_ctr_drbg_seed(
            &random_,
            mbedtls_entropy_func,
            &entropy_,
            personalization,
            sizeof(personalization) - 1U
        );
#endif
        if (result != 0) {
            free_random();
            REMOTE_TLS_NATIVE(entropy_free)(&entropy_);
            check(result, "seeding TLS RNG");
        }
#endif
    }
    ~Random() {
#if defined(REMOTE_EXEC_CPP_HAS_POLARSSL) || MBEDTLS_VERSION_NUMBER < 0x04000000
        free_random();
        REMOTE_TLS_NATIVE(entropy_free)(&entropy_);
#endif
    }
    static int generate(void* self, unsigned char* bytes, std::size_t size) {
#if !defined(REMOTE_EXEC_CPP_HAS_POLARSSL) && MBEDTLS_VERSION_NUMBER >= 0x04000000
        (void)self;
        return psa_generate_random(bytes, size) == PSA_SUCCESS ? 0 : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
#else
        return REMOTE_TLS_NATIVE(ctr_drbg_random)(
            &static_cast<Random*>(self)->random_,
            bytes,
            size
        );
#endif
    }
    Random(const Random&) = delete;
    Random& operator=(const Random&) = delete;

private:
#if defined(REMOTE_EXEC_CPP_HAS_POLARSSL) || MBEDTLS_VERSION_NUMBER < 0x04000000
    void free_random() {
#if defined(REMOTE_EXEC_CPP_HAS_POLARSSL) && POLARSSL_VERSION_NUMBER < 0x01030800
        // 1.3.6/1.3.7 have no ctr_drbg_free. Their DRBG and embedded AES state
        // own no heap allocations or mutexes; wipe the value as 1.3.8's free does.
        volatile unsigned char* bytes = reinterpret_cast<volatile unsigned char*>(&random_);
        for (std::size_t i = 0U; i < sizeof(random_); ++i)
            bytes[i] = 0U;
#else
        REMOTE_TLS_NATIVE(ctr_drbg_free)(&random_);
#endif
    }
    REMOTE_TLS_NATIVE(entropy_context) entropy_;
    REMOTE_TLS_NATIVE(ctr_drbg_context) random_;
#endif
};

class Certificate {
public:
    Certificate() {
        initialize_crypto();
        REMOTE_TLS_NATIVE(x509_crt_init)(&value);
    }
    ~Certificate() { REMOTE_TLS_NATIVE(x509_crt_free)(&value); }
    void parse(const std::vector<unsigned char>& bytes) {
        check(
            REMOTE_TLS_NATIVE(x509_crt_parse)(&value, bytes.data(), bytes.size()),
            "parsing TLS certificate"
        );
    }
    REMOTE_TLS_NATIVE(x509_crt) value;
    Certificate(const Certificate&) = delete;
    Certificate& operator=(const Certificate&) = delete;
};

class PrivateKey {
public:
    PrivateKey() { REMOTE_TLS_NATIVE(pk_init)(&value); }
    ~PrivateKey() { REMOTE_TLS_NATIVE(pk_free)(&value); }
    void parse(const std::vector<unsigned char>& bytes, Random& random) {
#if !defined(REMOTE_EXEC_CPP_HAS_POLARSSL) && MBEDTLS_VERSION_NUMBER >= 0x03000000                 \
    && MBEDTLS_VERSION_NUMBER < 0x04000000
        check(
            mbedtls_pk_parse_key(
                &value,
                bytes.data(),
                bytes.size(),
                nullptr,
                0U,
                Random::generate,
                &random
            ),
            "parsing TLS private key"
        );
#else
        (void)random;
        check(
            REMOTE_TLS_NATIVE(pk_parse_key)(&value, bytes.data(), bytes.size(), nullptr, 0U),
            "parsing TLS private key"
        );
#endif
    }
    REMOTE_TLS_NATIVE(pk_context) value;
    PrivateKey(const PrivateKey&) = delete;
    PrivateKey& operator=(const PrivateKey&) = delete;
};

class Material {
public:
    Material(const DaemonConfig& config, bool server)
        : identity_pem(read_pem(server ? config.tls_cert_pem : config.reverse_tls_cert_pem)),
          authority_pem(read_pem(server ? config.tls_ca_pem : config.reverse_tls_ca_pem)),
          key_pem(read_pem(server ? config.tls_key_pem : config.reverse_tls_key_pem)) {
        // Validate once when configuration is loaded. Native certificate public
        // keys can also acquire mutable verification caches, so sessions parse
        // their own native objects from these immutable in-memory PEM buffers.
        Certificate identity;
        Certificate authority;
        identity.parse(identity_pem);
        authority.parse(authority_pem);
        Random random;
        PrivateKey key;
        key.parse(key_pem, random);
#if defined(REMOTE_EXEC_CPP_HAS_POLARSSL) && POLARSSL_VERSION_NUMBER < 0x01031400                  \
    && !defined(REMOTE_EXEC_CPP_POLARSSL_SIGALG_PAIRS)
        static const bool warned = []() {
            REMOTE_EXEC_CPP_LOG(
                LOG_WARN,
                "tls",
                "This unpatched PolarSSL version can select an unsupported TLS signature/hash "
                "pair with ECDSA certificates. Use RSA identities at both endpoints, apply the "
                "signature-pair compatibility fix, or use PolarSSL 1.3.20 or newer."
            );
            return true;
        }();
        (void)warned;
#endif
#if defined(REMOTE_EXEC_CPP_HAS_POLARSSL) && POLARSSL_VERSION_NUMBER < 0x01030A00
        // Releases before 1.3.10 have no pk_check_pair. Use the same public
        // sign/verify interfaces as TLS rather than comparing private structs.
        unsigned char challenge[32];
        unsigned char signature[2U * POLARSSL_MPI_MAX_SIZE + 16U];
        std::size_t signature_size = 0U;
        check(Random::generate(&random, challenge, sizeof(challenge)), "checking TLS key RNG");
        check(
            pk_sign(
                &key.value,
                POLARSSL_MD_SHA256,
                challenge,
                sizeof(challenge),
                signature,
                &signature_size,
                Random::generate,
                &random
            ),
            "checking TLS private key signing"
        );
        check(
            pk_verify(
                &identity.value.pk,
                POLARSSL_MD_SHA256,
                challenge,
                sizeof(challenge),
                signature,
                signature_size
            ),
            "checking TLS certificate/private key pair"
        );
#elif !defined(REMOTE_EXEC_CPP_HAS_POLARSSL) && MBEDTLS_VERSION_NUMBER >= 0x03000000               \
    && MBEDTLS_VERSION_NUMBER < 0x04000000
        check(
            mbedtls_pk_check_pair(&identity.value.pk, &key.value, Random::generate, &random),
            "checking TLS certificate/private key pair"
        );
#else
        check(
            REMOTE_TLS_NATIVE(pk_check_pair)(&identity.value.pk, &key.value),
            "checking TLS certificate/private key pair"
        );
#endif
    }
    const std::vector<unsigned char> identity_pem;
    const std::vector<unsigned char> authority_pem;
    const std::vector<unsigned char> key_pem;
};

inline std::vector<unsigned char> certificate_der(const REMOTE_TLS_NATIVE(x509_crt) * certificate) {
    return std::vector<unsigned char>(
        certificate->raw.p,
        certificate->raw.p + certificate->raw.len
    );
}
inline std::vector<unsigned char> load_certificate_der(const std::string& path) {
    Certificate cert;
    cert.parse(read_pem(path));
    return certificate_der(&cert.value);
}

class Session {
public:
    Session(const Material& material, bool server, const std::string& name)
        : random_(), identity_(), authority_(), key_(), server_(server), initialized_(false),
          expected_ip_(server ? std::vector<unsigned char>() : tls_server_name_ip_address(name)),
          expected_dns_name_(!server && expected_ip_.empty() ? name : std::string()) {
        identity_.parse(material.identity_pem);
        authority_.parse(material.authority_pem);
        key_.parse(material.key_pem, random_);
#ifndef REMOTE_EXEC_CPP_HAS_POLARSSL
        mbedtls_ssl_init(&ssl_);
        mbedtls_ssl_config_init(&config_);
#endif
        try {
#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
            check(ssl_init(&ssl_), "initializing TLS session");
            initialized_ = true;
            ssl_set_endpoint(&ssl_, server ? SSL_IS_SERVER : SSL_IS_CLIENT);
            // 1.3 advertises only its cipher's transcript hash in
            // CertificateRequest. SHA-256 keeps P-256 client authentication
            // usable with peers that bind ECDSA algorithms to their curve.
            static const int cipher_suites[] =
                {TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, 0};
            ssl_set_ciphersuites(&ssl_, cipher_suites);
            ssl_set_authmode(&ssl_, SSL_VERIFY_REQUIRED);
            ssl_set_rng(&ssl_, Random::generate, &random_);
            // In 1.3 hostname controls SNI only. peer_cn is the independent
            // certificate-name check and borrows this session-owned string.
            ssl_set_ca_chain(
                &ssl_,
                &authority_.value,
                nullptr,
                expected_dns_name_.empty() ? nullptr : expected_dns_name_.c_str()
            );
            check(ssl_set_own_cert(&ssl_, &identity_.value, &key_.value), "setting TLS identity");
            ssl_set_min_version(&ssl_, SSL_MAJOR_VERSION_3, SSL_MINOR_VERSION_3);
#if defined(POLARSSL_SSL_RENEGOTIATION)
            ssl_set_renegotiation(&ssl_, SSL_RENEGOTIATION_DISABLED);
#endif
#if defined(POLARSSL_SSL_SESSION_TICKETS) && defined(POLARSSL_SSL_CLI_C)
            if (!server)
                ssl_set_session_tickets(&ssl_, SSL_SESSION_TICKETS_DISABLED);
#endif
            if (!expected_dns_name_.empty())
                check(
                    ssl_set_hostname(&ssl_, expected_dns_name_.c_str()),
                    "setting TLS expected server name"
                );
#else
            initialized_ = true;
            check(
                mbedtls_ssl_config_defaults(
                    &config_,
                    server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT,
                    MBEDTLS_SSL_TRANSPORT_STREAM,
                    MBEDTLS_SSL_PRESET_DEFAULT
                ),
                "configuring TLS session"
            );
            mbedtls_ssl_conf_authmode(&config_, MBEDTLS_SSL_VERIFY_REQUIRED);
#if defined(MBEDTLS_SSL_RENEGOTIATION)
            mbedtls_ssl_conf_renegotiation(&config_, MBEDTLS_SSL_RENEGOTIATION_DISABLED);
#endif
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_CLI_C)
            if (!server)
                mbedtls_ssl_conf_session_tickets(&config_, MBEDTLS_SSL_SESSION_TICKETS_DISABLED);
#if defined(MBEDTLS_SSL_PROTO_TLS1_3) && MBEDTLS_VERSION_NUMBER >= 0x03060000                      \
    && MBEDTLS_VERSION_NUMBER < 0x04000000
            // 3.6 separates TLS 1.3 notifications from TLS 1.2 tickets. In 4.x
            // conf_session_tickets above controls both protocol versions.
            mbedtls_ssl_conf_tls13_enable_signal_new_session_tickets(
                &config_,
                MBEDTLS_SSL_TLS1_3_SIGNAL_NEW_SESSION_TICKETS_DISABLED
            );
#endif
#endif
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_SRV_C)                             \
    && defined(MBEDTLS_SSL_PROTO_TLS1_3)
            mbedtls_ssl_conf_new_session_tickets(&config_, 0U);
#endif
#if defined(MBEDTLS_SSL_EARLY_DATA)
            mbedtls_ssl_conf_early_data(&config_, MBEDTLS_SSL_EARLY_DATA_DISABLED);
#endif
            // No async private-key callbacks, ticket encryption callbacks or
            // finite global ECP max-ops budget are installed by the daemon.
#if MBEDTLS_VERSION_NUMBER < 0x04000000
            mbedtls_ssl_conf_rng(&config_, Random::generate, &random_);
#endif
            mbedtls_ssl_conf_ca_chain(&config_, &authority_.value, nullptr);
            check(
                mbedtls_ssl_conf_own_cert(&config_, &identity_.value, &key_.value),
                "setting TLS identity"
            );
#if MBEDTLS_VERSION_NUMBER >= 0x04000000
            mbedtls_ssl_conf_min_tls_version(&config_, MBEDTLS_SSL_VERSION_TLS1_2);
#else
            mbedtls_ssl_conf_min_version(
                &config_,
                MBEDTLS_SSL_MAJOR_VERSION_3,
                MBEDTLS_SSL_MINOR_VERSION_3
            );
#endif
            check(mbedtls_ssl_setup(&ssl_, &config_), "initializing TLS session");
            if (!server) {
#if MBEDTLS_VERSION_NUMBER >= 0x02070000
                // Recent releases require an explicit name decision. IPs use
                // our exact iPAddress SAN check after native chain
                // verification, so intentionally omit DNS/CN matching.
                check(
                    mbedtls_ssl_set_hostname(
                        &ssl_,
                        !expected_dns_name_.empty() ? expected_dns_name_.c_str() : nullptr
                    ),
                    "setting TLS expected server name"
                );
#else
                // Before 2.7, a null hostname was rejected instead of clearing
                // native name checking.
                if (!expected_dns_name_.empty())
                    check(
                        mbedtls_ssl_set_hostname(&ssl_, expected_dns_name_.c_str()),
                        "setting TLS expected server name"
                    );
#endif
            }
#endif
        } catch (...) {
            free_native();
            throw;
        }
    }
    ~Session() { free_native(); }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    void set_bio(
        void* user,
        int (*send)(void*, const unsigned char*, std::size_t),
        int (*receive)(void*, unsigned char*, std::size_t)
    ) {
#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
        ssl_set_bio(&ssl_, receive, user, send, user);
#else
        mbedtls_ssl_set_bio(&ssl_, user, send, receive, nullptr);
#endif
    }
    int handshake() { return REMOTE_TLS_NATIVE(ssl_handshake)(&ssl_); }
    int read(unsigned char* bytes, std::size_t size) {
        int result;
        do {
            result = REMOTE_TLS_NATIVE(ssl_read)(&ssl_, bytes, size);
        } while (discarded_ticket(result) || pending_control_read(result));
        return result;
    }
    int write(const unsigned char* bytes, std::size_t size) {
        int result;
        do {
            result = REMOTE_TLS_NATIVE(ssl_write)(&ssl_, bytes, size);
        } while (discarded_ticket(result));
        return result;
    }
    void close() {
        if (initialized_)
            (void)REMOTE_TLS_NATIVE(ssl_close_notify)(&ssl_);
    }
    bool buffered_read() const {
#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
        return ssl_get_bytes_avail(&ssl_) > 0U;
#else
#if MBEDTLS_VERSION_NUMBER >= 0x02090000
        // A record may already be in the native encrypted input buffer even
        // before it has produced plaintext (notably after TLS 1.3 controls).
        return mbedtls_ssl_check_pending(&ssl_) != 0;
#else
        // TLS stream sessions here disable renegotiation and, on clients,
        // session tickets, so buffered application data is the only pending
        // native message that can require another read.
        return mbedtls_ssl_get_bytes_avail(&ssl_) > 0U;
#endif
#endif
    }
    std::vector<unsigned char> verified_peer_der() const {
        const auto peer = REMOTE_TLS_NATIVE(ssl_get_peer_cert)(&ssl_);
        if (REMOTE_TLS_NATIVE(ssl_get_verify_result)(&ssl_) != 0U || !peer)
            throw std::runtime_error("TLS peer certificate verification failed");
#ifdef REMOTE_EXEC_CPP_HAS_POLARSSL
        const char* purpose = server_ ? OID_CLIENT_AUTH : OID_SERVER_AUTH;
#else
        const char* purpose = server_ ? MBEDTLS_OID_CLIENT_AUTH : MBEDTLS_OID_SERVER_AUTH;
#endif
        check(
            REMOTE_TLS_NATIVE(x509_crt_check_extended_key_usage)(
                peer,
                purpose,
                std::strlen(purpose)
            ),
            "checking TLS peer certificate purpose"
        );
        auto der = certificate_der(peer);
        if (!expected_dns_name_.empty())
            verify_tls_peer_dns_name(der, expected_dns_name_);
        if (!expected_ip_.empty())
            verify_tls_peer_ip_address(der, expected_ip_);
        return der;
    }

private:
    bool pending_control_read(int result) const {
#if !defined(REMOTE_EXEC_CPP_HAS_POLARSSL) && MBEDTLS_VERSION_NUMBER >= 0x02090000
        // TLS 1.3 ticket recognition first returns WANT_READ while retaining
        // that already-buffered message for the next handshake step. Resume
        // that internal work before waiting for new transport bytes.
        return result == want_read && mbedtls_ssl_check_pending(&ssl_) != 0;
#else
        (void)result;
        return false;
#endif
    }
    static bool discarded_ticket(int result) {
#if !defined(REMOTE_EXEC_CPP_HAS_POLARSSL) && defined(MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
        // TLS 1.3 peers can send tickets even when resumption is disabled. 4.x
        // reports these without a separate notification switch. Consuming one
        // is internal progress, not a reason to wait for socket readiness. BIO
        // callbacks only drain finite ciphertext queues, bounding this work.
        return result == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET;
#else
        (void)result;
        return false;
#endif
    }
    void free_native() {
        if (initialized_) {
            REMOTE_TLS_NATIVE(ssl_free)(&ssl_);
#ifndef REMOTE_EXEC_CPP_HAS_POLARSSL
            mbedtls_ssl_config_free(&config_);
#endif
            initialized_ = false;
        }
    }
    Random random_;
    Certificate identity_;
    Certificate authority_;
    PrivateKey key_;
    bool server_;
    bool initialized_;
    const std::vector<unsigned char> expected_ip_;
    const std::string expected_dns_name_;
    REMOTE_TLS_NATIVE(ssl_context) ssl_;
#ifndef REMOTE_EXEC_CPP_HAS_POLARSSL
    mbedtls_ssl_config config_;
#endif
};

} // namespace tls_native

#undef REMOTE_TLS_NATIVE
#undef REMOTE_TLS_CONST
