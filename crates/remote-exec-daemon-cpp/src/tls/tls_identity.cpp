#include "tls/features.h"
#include "tls/tls_connection_transport.h"
#include "tls/tls_peer_policy.h"

#include <stdexcept>

#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
#include "tls/openssl_compat.h"
#include <openssl/pem.h>
#include <openssl/x509.h>
#elif defined(REMOTE_EXEC_CPP_HAS_WOLFSSL)
#include "tls/wolfssl_compat.h"
#elif defined(REMOTE_EXEC_CPP_HAS_MBEDTLS) || defined(REMOTE_EXEC_CPP_HAS_POLARSSL)
#include "tls/mbedtls_compat.h"
#endif

std::string load_tls_daemon_id(const std::string& path) {
#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
    openssl_compat::initialize();
    BIO* file = BIO_new_file(path.c_str(), "rb");
    if (!file)
        throw std::runtime_error(openssl_compat::error_string("opening daemon certificate"));
    std::unique_ptr<X509, decltype(&X509_free)> certificate(
        PEM_read_bio_X509(file, nullptr, nullptr, nullptr),
        &X509_free
    );
    BIO_free(file);
    if (!certificate)
        throw std::runtime_error(openssl_compat::error_string("reading daemon certificate"));
    const int length = i2d_X509(certificate.get(), nullptr);
    if (length <= 0)
        throw std::runtime_error("unable to encode daemon certificate");
    std::vector<unsigned char> der(static_cast<std::size_t>(length));
    unsigned char* output = der.data();
    if (i2d_X509(certificate.get(), &output) != length)
        throw std::runtime_error("unable to encode daemon certificate");
    return require_tls_principal(der, TlsPrincipalRole::Daemon);
#elif defined(REMOTE_EXEC_CPP_HAS_TLS)
    return require_tls_principal(tls_native::load_certificate_der(path), TlsPrincipalRole::Daemon);
#else
    (void)path;
    throw std::runtime_error("TLS requires a C++ daemon built with a TLS provider");
#endif
}
