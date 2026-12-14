#include "tls/tls_connection_transport.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/exception_message.h"
#include "platform/platform.h"
#include "port_forward/port_forward_socket_ops.h"
#include "tls/openssl_compat.h"
#include "tls/tls_peer_policy.h"

#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace {

std::vector<unsigned char> certificate_der(X509* certificate) {
    const int size = i2d_X509(certificate, nullptr);
    if (size <= 0) {
        throw std::runtime_error(openssl_compat::error_string("encoding certificate"));
    }
    std::vector<unsigned char> der(static_cast<std::size_t>(size));
    unsigned char* output = der.data();
    if (i2d_X509(certificate, &output) != size) {
        throw std::runtime_error(openssl_compat::error_string("encoding certificate"));
    }
    return der;
}

std::vector<unsigned char> load_certificate_der(const std::string& path) {
    BIO* file = BIO_new_file(path.c_str(), "rb");
    if (file == nullptr) {
        throw std::runtime_error(openssl_compat::error_string("opening pinned certificate"));
    }
    std::unique_ptr<X509, decltype(&X509_free)> certificate(
        PEM_read_bio_X509(file, nullptr, nullptr, nullptr),
        &X509_free
    );
    BIO_free(file);
    if (!certificate) {
        throw std::runtime_error(openssl_compat::error_string("reading pinned certificate"));
    }
    return certificate_der(certificate.get());
}

void configure_context_identity(
    SSL_CTX* context,
    const std::string& cert_path,
    const std::string& key_path,
    const std::string& ca_path
) {
    if (SSL_CTX_use_certificate_chain_file(context, cert_path.c_str()) != 1) {
        throw std::runtime_error(openssl_compat::error_string("loading TLS certificate"));
    }
    if (SSL_CTX_use_PrivateKey_file(context, key_path.c_str(), SSL_FILETYPE_PEM) != 1) {
        throw std::runtime_error(openssl_compat::error_string("loading TLS private key"));
    }
    if (SSL_CTX_check_private_key(context) != 1) {
        throw std::runtime_error("TLS private key does not match certificate");
    }
    if (SSL_CTX_load_verify_locations(context, ca_path.c_str(), nullptr) != 1) {
        throw std::runtime_error(openssl_compat::error_string("loading TLS CA certificate"));
    }
    if (!openssl_compat::set_minimum_tls12(context)) {
        throw std::runtime_error(openssl_compat::error_string("setting TLS minimum version"));
    }
    if (!openssl_compat::configure_server_ecdh(context)) {
        throw std::runtime_error(openssl_compat::error_string("configuring TLS ECDH"));
    }
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    SSL_CTX_set_options(context, SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif
}

std::string verify_peer(
    SSL* ssl,
    const TlsPeerPolicy& policy,
    const std::vector<unsigned char>& expected_ip,
    const std::string& deferred_host
) {
    const long verify_result = SSL_get_verify_result(ssl);
    if (verify_result != X509_V_OK) {
        throw std::runtime_error(
            std::string("TLS peer certificate verification failed: ")
            + X509_verify_cert_error_string(verify_result) + " (" + std::to_string(verify_result)
            + ")"
        );
    }
    std::unique_ptr<X509, decltype(&X509_free)> certificate(
        openssl_compat::peer_certificate(ssl),
        &X509_free
    );
    if (!certificate) {
        throw std::runtime_error("TLS peer did not present a certificate");
    }
    if (!deferred_host.empty()
        && X509_check_host(
               certificate.get(),
               deferred_host.c_str(),
               deferred_host.size(),
               0U,
               nullptr
           ) != 1) {
        throw std::runtime_error("TLS peer certificate does not match the expected DNS name");
    }
    const auto der = certificate_der(certificate.get());
    if (!deferred_host.empty())
        verify_tls_peer_dns_name(der, deferred_host);
    if (!expected_ip.empty())
        verify_tls_peer_ip_address(der, expected_ip);
    return authorize_tls_peer(policy, der);
}

} // namespace

class TlsContext {
public:
    TlsContext(SSL_CTX* context, const TlsPeerPolicy& policy)
        : context_(context), policy_(policy) {}

    ~TlsContext() { SSL_CTX_free(context_); }

    SSL_CTX* context() const { return context_; }
    const TlsPeerPolicy& policy() const { return policy_; }

private:
    SSL_CTX* context_;
    const TlsPeerPolicy policy_;
};

std::shared_ptr<TlsContext> make_tls_context(
    const SSL_METHOD* (*method_fn)(void),
    const std::string& cert_pem,
    const std::string& key_pem,
    const std::string& ca_pem,
    int verify_mode,
    const std::string& pinned_cert_pem,
    const std::vector<std::string>& allowed_broker_ids,
    const std::string& expected_broker_id,
    const std::string& own_id,
    bool broker,
    const char* context_label
) {
    openssl_compat::initialize();
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context(
        SSL_CTX_new(method_fn()),
        &SSL_CTX_free
    );
    if (!context) {
        throw std::runtime_error(
            openssl_compat::error_string(std::string("creating TLS ") + context_label + " context")
        );
    }
    configure_context_identity(context.get(), cert_pem, key_pem, ca_pem);
    const auto identity = require_tls_principal(
        load_certificate_der(cert_pem),
        broker ? TlsPrincipalRole::Broker : TlsPrincipalRole::Daemon
    );
    if (identity != own_id)
        throw std::runtime_error("TLS certificate principal does not match the configured node ID");
    SSL_CTX_set_verify(context.get(), verify_mode, nullptr);
    TlsPeerPolicy policy;
    if (!pinned_cert_pem.empty())
        policy.pinned_leaf_der = load_certificate_der(pinned_cert_pem);
    policy.allowed_broker_ids = allowed_broker_ids;
    policy.expected_broker_id = expected_broker_id;
    policy.expected_role = broker ? TlsPrincipalRole::Daemon : TlsPrincipalRole::Broker;
    const auto result = std::make_shared<TlsContext>(context.get(), policy);
    // TlsContext owns the pointer; release only relinquishes this temporary owner.
    (void)context.release(); // NOLINT(bugprone-unused-return-value)
    return result;
}

std::shared_ptr<TlsContext> make_tls_server_context(const DaemonConfig& config) {
    return make_tls_context(
        openssl_compat::server_method,
        config.tls_cert_pem,
        config.tls_key_pem,
        config.tls_ca_pem,
        SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
        config.tls_pinned_client_cert_pem,
        config.allowed_brokers,
        config.expected_broker_id,
        config.daemon_id,
        false,
        "server"
    );
}

std::shared_ptr<TlsContext> make_tls_client_context(const DaemonConfig& config) {
    return make_tls_context(
        openssl_compat::client_method,
        config.reverse_tls_cert_pem,
        config.reverse_tls_key_pem,
        config.reverse_tls_ca_pem,
        SSL_VERIFY_PEER,
        config.reverse_tls_pinned_server_cert_pem,
        config.allowed_brokers,
        config.expected_broker_id,
        config.daemon_id,
        false,
        "client"
    );
}

#ifdef REMOTE_EXEC_CPP_TESTING
std::shared_ptr<TlsContext> make_tls_test_broker_client_context(const DaemonConfig& config) {
    return make_tls_context(
        openssl_compat::client_method,
        config.reverse_tls_cert_pem,
        config.reverse_tls_key_pem,
        config.reverse_tls_ca_pem,
        SSL_VERIFY_PEER,
        config.reverse_tls_pinned_server_cert_pem,
        {},
        "",
        "00000000-0000-4000-8000-0000000000a1",
        true,
        "test broker"
    );
}
std::shared_ptr<TlsContext> make_tls_test_broker_server_context(const DaemonConfig& config) {
    return make_tls_context(
        openssl_compat::server_method,
        config.reverse_tls_cert_pem,
        config.reverse_tls_key_pem,
        config.reverse_tls_ca_pem,
        SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
        "",
        {},
        "",
        "00000000-0000-4000-8000-0000000000a1",
        true,
        "test broker"
    );
}
#endif

class OpenSslStream : public Stream {
public:
    OpenSslStream(
        UniqueSocket socket,
        SSL* ssl,
        const std::shared_ptr<TlsContext>& context,
        bool server,
        std::vector<unsigned char> expected_ip = {},
        std::string deferred_host = {}
    )
        : socket_(std::move(socket)), ssl_(ssl), context_(context),
          expected_ip_(std::move(expected_ip)), deferred_host_(std::move(deferred_host)),
          server_(server), handshake_done_(false), failed_(false), want_(0),
          continuation_(Continuation::None), read_wait_(IO_READ), write_wait_(IO_WRITE) {
        SSL_set_mode(ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        BIO* ssl_side = nullptr;
        if (BIO_new_bio_pair(&ssl_side, 64U * 1024U, &network_bio_, 64U * 1024U) != 1) {
            SSL_free(ssl_);
            ssl_ = nullptr;
            throw std::runtime_error("failed to allocate bounded TLS transport buffers");
        }
        SSL_set_bio(ssl_, ssl_side, ssl_side);
    }

    ~OpenSslStream() override { close(); }

    SOCKET native_fd() const override { return socket_.get(); }

    IoStatus handshake() override {
        if (progress_transport(IO_READ | IO_WRITE).status == IoStatus::Error)
            return IoStatus::Error;
        return ensure_handshake();
    }

    int wanted_events() const override { return want_ | transport_events(); }
    int transport_events() const override {
        if (!network_bio_ || failed_)
            return 0;
        return (!peer_eof_ && BIO_ctrl_get_write_guarantee(network_bio_) > 0U ? IO_READ : 0)
               | (BIO_ctrl_pending(network_bio_) > 0U || ciphertext_offset_ < ciphertext_length_
                      ? IO_WRITE
                      : 0);
    }
    WriteResult progress_transport(int events) override {
        if (failed_ || !network_bio_)
            return WriteResult(IoStatus::Error, 0U);
        std::size_t progress = 0U;
        // Portable bounded BIO APIs are shared by OpenSSL, LibreSSL and
        // BoringSSL; do not depend on OpenSSL-only BIO_nread/nwrite helpers.
        if (events & IO_WRITE) {
            if (ciphertext_offset_ == ciphertext_length_) {
                const int count = BIO_read(network_bio_, ciphertext_, sizeof(ciphertext_));
                ciphertext_offset_ = 0U;
                ciphertext_length_ = count > 0 ? static_cast<std::size_t>(count) : 0U;
            }
            if (ciphertext_offset_ < ciphertext_length_) {
                const int sent = send_bounded(
                    socket_.get(),
                    ciphertext_ + ciphertext_offset_,
                    ciphertext_length_ - ciphertext_offset_,
                    0
                );
                if (sent > 0) {
                    ciphertext_offset_ += static_cast<std::size_t>(sent);
                    progress += static_cast<std::size_t>(sent);
                } else {
                    const int error = sent < 0 ? last_socket_error() : 0;
                    if (sent == 0 || !would_block_error(error)) {
                        fail(
                            sent == 0 ? "TLS transport send made no progress"
                                      : socket_error_message("TLS transport send", error)
                        );
                        return WriteResult(IoStatus::Error, 0U);
                    }
                }
            }
        }
        if ((events & IO_READ) && !peer_eof_) {
            char incoming[16384];
            const auto available =
                std::min<std::size_t>(sizeof(incoming), BIO_ctrl_get_write_guarantee(network_bio_));
            if (available) {
                const int received = recv_bounded(socket_.get(), incoming, available, 0);
                if (received > 0) {
                    if (BIO_write(network_bio_, incoming, received) != received) {
                        fail(openssl_compat::error_string("TLS transport BIO_write"));
                        return WriteResult(IoStatus::Error, 0U);
                    }
                    progress += static_cast<std::size_t>(received);
                } else if (received == 0) {
                    peer_eof_ = true;
                    (void)BIO_shutdown_wr(network_bio_);
                } else {
                    const int error = last_socket_error();
                    if (!would_block_error(error)) {
                        fail(socket_error_message("TLS transport recv", error));
                        return WriteResult(IoStatus::Error, 0U);
                    }
                }
            }
        }
        return WriteResult(IoStatus::Ok, progress);
    }
    int read_events() const override {
        return continuation_ == Continuation::Write ? 0 : read_wait_;
    }
    int write_events() const override {
        return continuation_ == Continuation::Read ? 0 : write_wait_;
    }
    bool buffered_read() const override {
        return ssl_ && continuation_ != Continuation::Write
               && (plaintext_offset_ < plaintext_length_ || SSL_pending(ssl_) > 0
                   || BIO_ctrl_pending(SSL_get_rbio(ssl_)) > 0 || peer_eof_);
    }

    const std::string& authenticated_broker_id() const override { return authenticated_broker_id_; }

    ReadResult read(char* data, std::size_t size) override {
        if (!size)
            return ReadResult(IoStatus::Ok, 0U);
        if (plaintext_offset_ < plaintext_length_)
            return copy_plaintext(data, size);
        if (progress_transport(IO_READ | IO_WRITE).status == IoStatus::Error)
            return ReadResult(IoStatus::Error, 0U);
        if (continuation_ == Continuation::Write)
            return ReadResult(IoStatus::WouldBlock, 0U);
        const IoStatus handshake = ensure_handshake();
        if (handshake != IoStatus::Ok) {
            read_wait_ = want_;
            continuation_ = want_ == IO_WRITE ? Continuation::Read : Continuation::None;
            return ReadResult(handshake, 0U);
        }
        ERR_clear_error();
        const int result = SSL_read(ssl_, plaintext_, sizeof(plaintext_));
        if (result > 0) {
            want_ = 0;
            read_wait_ = IO_READ;
            continuation_ = Continuation::None;
            plaintext_offset_ = 0U;
            plaintext_length_ = static_cast<std::size_t>(result);
            return copy_plaintext(data, size);
        }
        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            want_ = error == SSL_ERROR_WANT_READ ? IO_READ : IO_WRITE;
            read_wait_ = want_;
            continuation_ = want_ == IO_WRITE ? Continuation::Read : Continuation::None;
            return ReadResult(IoStatus::WouldBlock, 0U);
        }
        if (error == SSL_ERROR_ZERO_RETURN || (error == SSL_ERROR_SYSCALL && result == 0)) {
            want_ = 0;
            read_wait_ = IO_READ;
            continuation_ = Continuation::None;
            return ReadResult(IoStatus::Eof, 0U);
        }
        fail_ssl("TLS read", error);
        return ReadResult(IoStatus::Error, 0U);
    }

    WriteResult write(const char* data, std::size_t size) override {
        if (!size)
            return WriteResult(IoStatus::Ok, 0U);
        if (progress_transport(IO_READ | IO_WRITE).status == IoStatus::Error)
            return WriteResult(IoStatus::Error, 0U);
        if (continuation_ == Continuation::None
            && (BIO_ctrl_pending(network_bio_) > 0U || ciphertext_offset_ < ciphertext_length_)) {
            write_wait_ = IO_WRITE;
            return WriteResult(IoStatus::WouldBlock, 0U);
        }
        if (continuation_ == Continuation::Read)
            return WriteResult(IoStatus::WouldBlock, 0U);
        const IoStatus handshake = ensure_handshake();
        if (handshake != IoStatus::Ok) {
            write_wait_ = want_;
            continuation_ = Continuation::Write;
            return WriteResult(handshake, 0U);
        }
        ERR_clear_error();
        const int result =
            SSL_write(ssl_, data, static_cast<int>(std::min<std::size_t>(size, 16U * 1024U)));
        if (result > 0) {
            want_ = 0;
            write_wait_ = IO_WRITE;
            continuation_ = Continuation::None;
            return WriteResult(IoStatus::Ok, static_cast<std::size_t>(result));
        }
        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            want_ = error == SSL_ERROR_WANT_READ ? IO_READ : IO_WRITE;
            write_wait_ = want_;
            continuation_ = Continuation::Write;
            return WriteResult(IoStatus::WouldBlock, 0U);
        }
        fail_ssl("TLS write", error);
        return WriteResult(IoStatus::Error, 0U);
    }

    void close() override {
        if (ssl_ != nullptr) {
            (void)SSL_shutdown(ssl_);
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        if (network_bio_) {
            BIO_free(network_bio_);
            network_bio_ = nullptr;
        }
        socket_.reset();
    }

private:
    ReadResult copy_plaintext(char* data, std::size_t size) {
        const auto take = std::min(size, plaintext_length_ - plaintext_offset_);
        std::memcpy(data, plaintext_ + plaintext_offset_, take);
        plaintext_offset_ += take;
        return ReadResult(IoStatus::Ok, take);
    }
    IoStatus ensure_handshake() {
        if (handshake_done_) {
            return IoStatus::Ok;
        }
        if (failed_) {
            return IoStatus::Error;
        }
        ERR_clear_error();
        const int result = server_ ? SSL_accept(ssl_) : SSL_connect(ssl_);
        if (result == 1) {
            try {
                authenticated_broker_id_ =
                    verify_peer(ssl_, context_->policy(), expected_ip_, deferred_host_);
            } catch (...) {
                fail("TLS peer authorization: " + exception_message(std::current_exception()));
                return IoStatus::Error;
            }
            handshake_done_ = true;
            want_ = 0;
            return IoStatus::Ok;
        }
        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            want_ = error == SSL_ERROR_WANT_READ ? IO_READ : IO_WRITE;
            return IoStatus::WouldBlock;
        }
        fail_ssl(server_ ? "TLS server handshake" : "TLS client handshake", error);
        return IoStatus::Error;
    }

    void fail_ssl(const std::string& operation, int ssl_error) {
        fail(
            openssl_compat::error_string(
                operation + " (SSL_get_error=" + std::to_string(ssl_error) + ")"
            )
            + (peer_eof_ ? "; peer closed transport" : "")
        );
    }
    void fail(std::string failure) {
        record_failure(std::move(failure));
        failed_ = true;
        want_ = 0;
    }

    UniqueSocket socket_;
    SSL* ssl_;
    BIO* network_bio_ = nullptr;
    char plaintext_[16384];
    std::size_t plaintext_offset_ = 0U;
    std::size_t plaintext_length_ = 0U;
    char ciphertext_[16384];
    std::size_t ciphertext_offset_ = 0U;
    std::size_t ciphertext_length_ = 0U;
    bool peer_eof_ = false;
    std::shared_ptr<TlsContext> context_;
    std::vector<unsigned char> expected_ip_;
    std::string deferred_host_;
    std::string authenticated_broker_id_;
    bool server_;
    bool handshake_done_;
    bool failed_;
    enum class Continuation : std::uint8_t { None, Read, Write };
    int want_; // Compatibility for serial reverse registration, never mux dispatch.
    Continuation continuation_;
    int read_wait_;
    int write_wait_;
};

std::shared_ptr<Stream> make_tls_server_stream(
    UniqueSocket socket,
    const std::shared_ptr<TlsContext>& context
) {
    SSL* ssl = SSL_new(context->context());
    if (ssl == nullptr) {
        throw std::runtime_error(openssl_compat::error_string("creating TLS server stream"));
    }
    return std::make_shared<OpenSslStream>(std::move(socket), ssl, context, true);
}

std::shared_ptr<Stream> make_tls_client_stream(
    UniqueSocket socket,
    const std::shared_ptr<TlsContext>& context,
    const std::string& server_name
) {
    auto expected_ip = tls_server_name_ip_address(server_name);
    std::string deferred_host = expected_ip.empty() ? server_name : std::string();
    SSL* ssl = SSL_new(context->context());
    if (ssl == nullptr
        || (!server_name.empty() && expected_ip.empty()
            && (server_name.find('\0') != std::string::npos
                || SSL_set_tlsext_host_name(ssl, server_name.c_str()) != 1
                || !openssl_compat::set_expected_host(ssl, server_name, deferred_host)))) {
        if (ssl != nullptr) {
            SSL_free(ssl);
        }
        throw std::runtime_error(openssl_compat::error_string("creating TLS client stream"));
    }
    return std::make_shared<OpenSslStream>(
        std::move(socket),
        ssl,
        context,
        false,
        std::move(expected_ip),
        std::move(deferred_host)
    );
}

#endif
