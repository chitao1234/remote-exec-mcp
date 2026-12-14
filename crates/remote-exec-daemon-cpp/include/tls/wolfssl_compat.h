#pragma once

#if defined(WOLFSSL_USER_SETTINGS)
#include <wolfssl/wolfcrypt/settings.h>
#else
#include <wolfssl/options.h>
#endif
#include <wolfssl/ssl.h>
#include <wolfssl/version.h>
#include <wolfssl/wolfcrypt/asn_public.h>

#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/config.h"
#include "tls/read_pem.h"
#include "tls/tls_peer_policy.h"

#if LIBWOLFSSL_VERSION_HEX < 0x03003003
#error "The C++ TLS provider requires wolfSSL 3.3.3 or later"
#endif
#if !defined(HAVE_SNI) || !defined(HAVE_SUPPORTED_CURVES) || !defined(OPENSSL_EXTRA)               \
    || defined(SINGLE_THREADED) || defined(IGNORE_KEY_EXTENSIONS)
#error                                                                                             \
    "wolfSSL must provide SNI, supported curves, OpenSSL extra APIs and thread safety, with X.509 key usage checks"
#endif

namespace tls_native {

constexpr int want_read = -SSL_ERROR_WANT_READ;
constexpr int want_write = -SSL_ERROR_WANT_WRITE;
constexpr int closed = -SSL_ERROR_ZERO_RETURN;

inline bool retry(int result) {
    return result == want_read || result == want_write;
}
inline bool needs_write(int result) {
    return result == want_write;
}
inline bool eof(int result) {
    return result == closed;
}

inline std::string error_string(const std::string& operation, int result) {
    char text[256] = {};
    wolfSSL_ERR_error_string_n(static_cast<unsigned long>(result), text, sizeof(text));
    return operation + ": " + text + " (" + std::to_string(result) + ")";
}
inline void check(int result, const char* operation) {
    if (result != SSL_SUCCESS)
        throw std::runtime_error(error_string(operation, result));
}

inline int pem_length(const std::vector<unsigned char>& pem) {
    if (pem.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error("TLS PEM file is too large");
    return static_cast<int>(pem.size() - 1U);
}

inline std::vector<unsigned char> load_certificate_der(const std::string& path) {
    const auto pem = read_pem(path);
    const int length = pem_length(pem);
    std::vector<unsigned char> der(length);
    const int written = wolfSSL_CertPemToDer(pem.data(), length, der.data(), length, CERT_TYPE);
    if (written <= 0)
        throw std::runtime_error(error_string("reading pinned TLS certificate", written));
    der.resize(static_cast<std::size_t>(written));
    return der;
}

// The native context owns the loaded credentials. All options and callbacks
// are installed before publication to reactor threads.
class Material {
public:
    Material(const DaemonConfig& config, bool server) {
        struct Library {
            Library() { check(wolfSSL_Init(), "initializing wolfSSL"); }
            ~Library() { (void)wolfSSL_Cleanup(); }
        };
        static const Library library;
        auto* method = tls_method(server);
        if (!method)
            throw std::runtime_error("unable to allocate wolfSSL method");
        context_.reset(wolfSSL_CTX_new(method));
        if (!context_)
            throw std::runtime_error("unable to allocate wolfSSL context");
        auto* ctx = context_.get();
        const auto identity = read_pem(server ? config.tls_cert_pem : config.reverse_tls_cert_pem);
        const auto key = read_pem(server ? config.tls_key_pem : config.reverse_tls_key_pem);
        const auto ca = read_pem(server ? config.tls_ca_pem : config.reverse_tls_ca_pem);
        check(
            wolfSSL_CTX_use_certificate_chain_buffer(ctx, identity.data(), pem_length(identity)),
            "loading TLS certificate chain"
        );
        check(
            wolfSSL_CTX_use_PrivateKey_buffer(ctx, key.data(), pem_length(key), SSL_FILETYPE_PEM),
            "loading TLS private key"
        );
        check(
            wolfSSL_CTX_load_verify_buffer(ctx, ca.data(), pem_length(ca), SSL_FILETYPE_PEM),
            "loading TLS trust anchors"
        );
        wolfSSL_CTX_set_verify(
            ctx,
            SSL_VERIFY_PEER | (server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0),
            nullptr
        );
#ifndef NO_SESSION_CACHE
        (void)wolfSSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
#endif
        wolfSSL_SetIOSend(ctx, send_ciphertext);
        wolfSSL_SetIORecv(ctx, receive_ciphertext);
    }

private:
    friend class Session;
    WOLFSSL_CTX* get() const { return context_.get(); }

    static WOLFSSL_METHOD* tls_method(bool server) {
#if defined(WOLFSSL_TLS13) && defined(HAVE_SESSION_TICKET) && !defined(WOLFSSL_TICKET_NONCE_MALLOC)
        // Some wolfSSL builds reject TLS 1.3 tickets with longer nonces,
        // including those sent by rustls. Keep reverse TLS usable on them.
        if (!server)
            return wolfTLSv1_2_client_method();
#endif
        return server ? wolfSSLv23_server_method() : wolfSSLv23_client_method();
    }

    static int send_ciphertext(WOLFSSL*, char* data, int size, void* user);
    static int receive_ciphertext(WOLFSSL*, char* data, int size, void* user);
    std::unique_ptr<WOLFSSL_CTX, decltype(&wolfSSL_CTX_free)> context_{nullptr, wolfSSL_CTX_free};
};

class Session {
public:
    Session(const Material& material, bool server, const std::string& name)
        : ssl_(wolfSSL_new(material.get()), wolfSSL_free), server_(server),
          expected_name_(server ? std::string() : name) {
        if (!ssl_)
            throw std::runtime_error("unable to allocate wolfSSL session");
        // The 3.3.3 API configures the downgrade floor on the session.
        check(wolfSSL_SetMinVersion(ssl_.get(), WOLFSSL_TLSV1_2), "setting minimum TLS version");
        if (!server_) {
            if (name.size() > 253U || name.find('\0') != std::string::npos)
                throw std::runtime_error("invalid TLS server name");
#if LIBWOLFSSL_VERSION_HEX < 0x04000000
            // Older clients need an explicit supported_groups extension for
            // rustls to select an ECDHE group.
            check(
                wolfSSL_UseSupportedCurve(ssl_.get(), WOLFSSL_ECC_SECP256R1),
                "advertising the TLS P-256 group"
            );
#endif
            expected_ip_ = tls_server_name_ip_address(name);
            if (!name.empty() && expected_ip_.empty())
                check(
                    wolfSSL_UseSNI(
                        ssl_.get(),
                        WOLFSSL_SNI_HOST_NAME,
                        name.data(),
                        static_cast<unsigned short>(name.size())
                    ),
                    "setting TLS SNI"
                );
        }
    }

    void set_bio(
        void* user,
        int (*send)(void*, const unsigned char*, std::size_t),
        int (*receive)(void*, unsigned char*, std::size_t)
    ) {
        user_ = user;
        send_ = send;
        receive_ = receive;
        wolfSSL_SetIOReadCtx(ssl_.get(), this);
        wolfSSL_SetIOWriteCtx(ssl_.get(), this);
    }

    int handshake() {
        const int result = server_ ? wolfSSL_accept(ssl_.get()) : wolfSSL_connect(ssl_.get());
        return result == SSL_SUCCESS ? 0 : failure(result);
    }
    int read(unsigned char* data, std::size_t size) {
        const int result = wolfSSL_read(ssl_.get(), data, static_cast<int>(size));
        return result > 0 ? result : failure(result);
    }
    int write(const unsigned char* data, std::size_t size) {
        const int result = wolfSSL_write(ssl_.get(), data, static_cast<int>(size));
        return result > 0 ? result : failure(result);
    }
    void close() { (void)wolfSSL_shutdown(ssl_.get()); }
    bool buffered_read() const { return wolfSSL_pending(ssl_.get()) > 0; }

    std::vector<unsigned char> verified_peer_der() const {
        // Keep policy on the exact leaf verified by wolfSSL. In 3.3.3 the
        // peer is borrowed and X509_free is a no-op. Newer versions own a
        // reference or copy which X509_free releases.
        std::unique_ptr<WOLFSSL_X509, decltype(&wolfSSL_X509_free)> peer(
            wolfSSL_get_peer_certificate(ssl_.get()),
            wolfSSL_X509_free
        );
        int length = 0;
        const auto* data = wolfSSL_X509_get_der(peer.get(), &length);
        if (!data || length <= 0)
            throw std::runtime_error("TLS peer did not present a certificate");
        std::vector<unsigned char> der(data, data + length);
        if (!server_ && !expected_name_.empty()) {
            if (expected_ip_.empty())
                verify_tls_peer_dns_name(der, expected_name_);
            else
                verify_tls_peer_ip_address(der, expected_ip_);
        }
        return der;
    }

private:
    friend class Material;
    int failure(int result) const {
        const int error = wolfSSL_get_error(ssl_.get(), result);
        // WANT and close-notify are positive OpenSSL-style codes. Reserve
        // positive values in this adapter for successful byte counts.
        return error > 0 ? -error : (error ? error : WOLFSSL_CBIO_ERR_GENERAL);
    }
    std::unique_ptr<WOLFSSL, decltype(&wolfSSL_free)> ssl_;
    bool server_;
    std::string expected_name_;
    std::vector<unsigned char> expected_ip_;
    void* user_ = nullptr;
    int (*send_)(void*, const unsigned char*, std::size_t) = nullptr;
    int (*receive_)(void*, unsigned char*, std::size_t) = nullptr;
};

inline int Material::send_ciphertext(WOLFSSL*, char* data, int size, void* user) {
    auto& session = *static_cast<Session*>(user);
    const int result = session.send_(
        session.user_,
        reinterpret_cast<const unsigned char*>(data),
        static_cast<std::size_t>(size)
    );
    return result == want_write ? WOLFSSL_CBIO_ERR_WANT_WRITE : result;
}

inline int Material::receive_ciphertext(WOLFSSL*, char* data, int size, void* user) {
    auto& session = *static_cast<Session*>(user);
    const int result = session.receive_(
        session.user_,
        reinterpret_cast<unsigned char*>(data),
        static_cast<std::size_t>(size)
    );
    if (result == want_read)
        return WOLFSSL_CBIO_ERR_WANT_READ;
    return result == 0 ? WOLFSSL_CBIO_ERR_CONN_CLOSE : result;
}

} // namespace tls_native
