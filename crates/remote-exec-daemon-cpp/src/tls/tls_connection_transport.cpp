#include "tls/tls_connection_transport.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "platform/platform.h"
#include "port_forward/port_forward_socket_ops.h"
#include "tls/openssl_compat.h"

#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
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
    X509* certificate = PEM_read_bio_X509(file, nullptr, nullptr, nullptr);
    BIO_free(file);
    if (certificate == nullptr) {
        throw std::runtime_error(openssl_compat::error_string("reading pinned certificate"));
    }
    const std::vector<unsigned char> der = certificate_der(certificate);
    X509_free(certificate);
    return der;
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

std::vector<std::string> certificate_principals(X509* certificate, const std::string& prefix) {
    std::vector<std::string> principals;
    const int extension_count = X509_get_ext_count(certificate);
    for (int extension_index = 0; extension_index < extension_count; ++extension_index) {
        X509_EXTENSION* extension = X509_get_ext(certificate, extension_index);
        if (extension == nullptr
            || OBJ_obj2nid(X509_EXTENSION_get_object(extension)) != NID_subject_alt_name) {
            continue;
        }
        GENERAL_NAMES* names = static_cast<GENERAL_NAMES*>(X509V3_EXT_d2i(extension));
        if (names == nullptr) {
            continue;
        }
        const int count = sk_GENERAL_NAME_num(names);
        for (int i = 0; i < count; ++i) {
            GENERAL_NAME* name = sk_GENERAL_NAME_value(names, i);
            if (name == nullptr || name->type != GEN_URI) {
                continue;
            }
            const ASN1_IA5STRING* uri = name->d.uniformResourceIdentifier;
            if (uri == nullptr) {
                continue;
            }
#if OPENSSL_VERSION_NUMBER < 0x10100000L
            const unsigned char* data = ASN1_STRING_data(const_cast<ASN1_IA5STRING*>(uri));
#else
            const unsigned char* data = ASN1_STRING_get0_data(uri);
#endif
            const std::string value(
                reinterpret_cast<const char*>(data),
                static_cast<std::size_t>(ASN1_STRING_length(uri))
            );
            if (value.compare(0, prefix.size(), prefix) == 0) {
                principals.push_back(value.substr(prefix.size()));
            }
        }
        GENERAL_NAMES_free(names);
    }
    return principals;
}

std::string verify_peer(
    SSL* ssl,
    const std::vector<unsigned char>& pinned_peer,
    const std::vector<std::string>& allowed_broker_ids,
    const std::string& expected_broker_id
) {
    if (SSL_get_verify_result(ssl) != X509_V_OK) {
        throw std::runtime_error("TLS peer certificate verification failed");
    }
    X509* certificate = openssl_compat::peer_certificate(ssl);
    if (certificate == nullptr) {
        throw std::runtime_error("TLS peer did not present a certificate");
    }
    if (!pinned_peer.empty() && certificate_der(certificate) != pinned_peer) {
        X509_free(certificate);
        throw std::runtime_error("pinned TLS peer certificate mismatch");
    }
    const std::string broker_prefix = "urn:remote-exec:broker:";
    std::string authenticated_broker_id;
    if (!allowed_broker_ids.empty() || !expected_broker_id.empty()) {
        const std::vector<std::string> principals =
            certificate_principals(certificate, broker_prefix);
        if (principals.size() != 1U) {
            X509_free(certificate);
            throw std::runtime_error("TLS certificate must carry exactly one broker principal");
        }
        authenticated_broker_id = principals[0];
    }
    if (!allowed_broker_ids.empty()) {
        bool allowed = false;
        for (std::size_t i = 0; i < allowed_broker_ids.size(); ++i) {
            if (allowed_broker_ids[i] == authenticated_broker_id) {
                allowed = true;
            }
        }
        if (!allowed) {
            X509_free(certificate);
            throw std::runtime_error("TLS client broker principal is not allowlisted");
        }
    }
    if (!expected_broker_id.empty() && authenticated_broker_id != expected_broker_id) {
        X509_free(certificate);
        throw std::runtime_error("TLS server broker principal does not match expected id");
    }
    X509_free(certificate);
    return authenticated_broker_id;
}

} // namespace

class TlsContext {
public:
    TlsContext(
        SSL_CTX* context,
        const std::vector<unsigned char>& pinned_peer,
        const std::vector<std::string>& allowed_broker_ids,
        const std::string& expected_broker_id
    )
        : context_(context), pinned_peer_(pinned_peer), allowed_broker_ids_(allowed_broker_ids),
          expected_broker_id_(expected_broker_id) {}

    ~TlsContext() { SSL_CTX_free(context_); }

    SSL_CTX* context() const { return context_; }
    const std::vector<unsigned char>& pinned_peer() const { return pinned_peer_; }
    const std::vector<std::string>& allowed_broker_ids() const { return allowed_broker_ids_; }
    const std::string& expected_broker_id() const { return expected_broker_id_; }

private:
    SSL_CTX* context_;
    std::vector<unsigned char> pinned_peer_;
    std::vector<std::string> allowed_broker_ids_;
    std::string expected_broker_id_;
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
    const char* context_label
) {
    openssl_compat::initialize();
    SSL_CTX* context = SSL_CTX_new(method_fn());
    if (context == nullptr) {
        throw std::runtime_error(
            openssl_compat::error_string(std::string("creating TLS ") + context_label + " context")
        );
    }
    try {
        configure_context_identity(context, cert_pem, key_pem, ca_pem);
        SSL_CTX_set_verify(context, verify_mode, nullptr);
        const std::vector<unsigned char> pin = pinned_cert_pem.empty()
                                                   ? std::vector<unsigned char>()
                                                   : load_certificate_der(pinned_cert_pem);
        return std::shared_ptr<TlsContext>(
            new TlsContext(context, pin, allowed_broker_ids, expected_broker_id)
        );
    } catch (...) {
        SSL_CTX_free(context);
        throw;
    }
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
        "",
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
        "",
        std::vector<std::string>(),
        config.expected_broker_id,
        "client"
    );
}

class OpenSslStream : public Stream {
public:
    OpenSslStream(
        UniqueSocket socket,
        SSL* ssl,
        const std::vector<unsigned char>& pinned_peer,
        const std::vector<std::string>& allowed_broker_ids,
        const std::string& expected_broker_id,
        bool server
    )
        : socket_(std::move(socket)), ssl_(ssl), pinned_peer_(pinned_peer),
          allowed_broker_ids_(allowed_broker_ids), expected_broker_id_(expected_broker_id),
          server_(server), handshake_done_(false), failed_(false), error_(), want_(0) {
        SSL_set_mode(ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    }

    ~OpenSslStream() override { close(); }

    SOCKET native_fd() const override { return socket_.get(); }

    int wanted_events() const override { return want_; }

    const std::string& authenticated_broker_id() const override { return authenticated_broker_id_; }

    ReadResult read(char* data, std::size_t size) override {
        const IoStatus handshake = ensure_handshake();
        if (handshake != IoStatus::Ok) {
            return ReadResult(handshake, 0U);
        }
        const int result = SSL_read(ssl_, data, static_cast<int>(bounded_socket_io_size(size)));
        if (result > 0) {
            want_ = 0;
            return ReadResult(IoStatus::Ok, static_cast<std::size_t>(result));
        }
        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            want_ = error == SSL_ERROR_WANT_READ ? IO_READ : IO_WRITE;
            return ReadResult(IoStatus::WouldBlock, 0U);
        }
        if (error == SSL_ERROR_ZERO_RETURN || (error == SSL_ERROR_SYSCALL && result == 0)) {
            want_ = 0;
            return ReadResult(IoStatus::Eof, 0U);
        }
        fail("TLS read");
        return ReadResult(IoStatus::Error, 0U);
    }

    WriteResult write(const char* data, std::size_t size) override {
        const IoStatus handshake = ensure_handshake();
        if (handshake != IoStatus::Ok) {
            return WriteResult(handshake, 0U);
        }
        const int result = SSL_write(ssl_, data, static_cast<int>(bounded_socket_io_size(size)));
        if (result > 0) {
            want_ = 0;
            return WriteResult(IoStatus::Ok, static_cast<std::size_t>(result));
        }
        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            want_ = error == SSL_ERROR_WANT_READ ? IO_READ : IO_WRITE;
            return WriteResult(IoStatus::WouldBlock, 0U);
        }
        fail("TLS write");
        return WriteResult(IoStatus::Error, 0U);
    }

    void close() override {
        if (ssl_ != nullptr) {
            (void)SSL_shutdown(ssl_);
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        socket_.reset();
    }

private:
    IoStatus ensure_handshake() {
        if (handshake_done_) {
            return IoStatus::Ok;
        }
        if (failed_) {
            return IoStatus::Error;
        }
        const int result = server_ ? SSL_accept(ssl_) : SSL_connect(ssl_);
        if (result == 1) {
            try {
                authenticated_broker_id_ =
                    verify_peer(ssl_, pinned_peer_, allowed_broker_ids_, expected_broker_id_);
            } catch (const std::exception& ex) {
                fail(ex.what());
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
        fail(server_ ? "TLS server handshake" : "TLS client handshake");
        return IoStatus::Error;
    }

    void fail(const std::string& operation) {
        failed_ = true;
        error_ = openssl_compat::error_string(operation);
        want_ = 0;
    }

    UniqueSocket socket_;
    SSL* ssl_;
    std::vector<unsigned char> pinned_peer_;
    std::vector<std::string> allowed_broker_ids_;
    std::string expected_broker_id_;
    std::string authenticated_broker_id_;
    bool server_;
    bool handshake_done_;
    bool failed_;
    std::string error_;
    int want_;
};

std::shared_ptr<Stream> make_tls_server_stream(
    UniqueSocket socket,
    const std::shared_ptr<TlsContext>& context
) {
    SSL* ssl = SSL_new(context->context());
    if (ssl == nullptr || SSL_set_fd(ssl, static_cast<int>(socket.get())) != 1) {
        if (ssl != nullptr) {
            SSL_free(ssl);
        }
        throw std::runtime_error(openssl_compat::error_string("creating TLS server stream"));
    }
    return std::shared_ptr<Stream>(new OpenSslStream(
        std::move(socket),
        ssl,
        context->pinned_peer(),
        context->allowed_broker_ids(),
        context->expected_broker_id(),
        true
    ));
}

std::shared_ptr<Stream> make_tls_client_stream(
    UniqueSocket socket,
    const std::shared_ptr<TlsContext>& context,
    const std::string& server_name
) {
    SSL* ssl = SSL_new(context->context());
    if (ssl == nullptr || SSL_set_fd(ssl, static_cast<int>(socket.get())) != 1
        || SSL_set_tlsext_host_name(ssl, server_name.c_str()) != 1
        || !openssl_compat::set_expected_host(ssl, server_name)) {
        if (ssl != nullptr) {
            SSL_free(ssl);
        }
        throw std::runtime_error(openssl_compat::error_string("creating TLS client stream"));
    }
    return std::shared_ptr<Stream>(new OpenSslStream(
        std::move(socket),
        ssl,
        context->pinned_peer(),
        context->allowed_broker_ids(),
        context->expected_broker_id(),
        false
    ));
}

#else

class TlsContext {};

namespace {
std::runtime_error tls_disabled_error() {
    return std::runtime_error("TLS requires a C++ daemon built with TLS=openssl");
}
} // namespace

std::shared_ptr<TlsContext> make_tls_server_context(const DaemonConfig&) {
    throw tls_disabled_error();
}

std::shared_ptr<TlsContext> make_tls_client_context(const DaemonConfig&) {
    throw tls_disabled_error();
}

std::shared_ptr<Stream> make_tls_server_stream(UniqueSocket, const std::shared_ptr<TlsContext>&) {
    throw tls_disabled_error();
}

std::shared_ptr<Stream> make_tls_client_stream(
    UniqueSocket,
    const std::shared_ptr<TlsContext>&,
    const std::string&
) {
    throw tls_disabled_error();
}

#endif
