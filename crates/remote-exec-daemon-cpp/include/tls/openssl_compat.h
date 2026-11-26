#pragma once

#include <string>

#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
// BoringSSL's C API is C++11-compatible. Its optional C++ helpers require a
// newer language standard and are not used by the daemon.
#ifndef BORINGSSL_NO_CXX
#define BORINGSSL_NO_CXX 1
#endif
#include <openssl/ssl.h>
#endif

namespace openssl_compat {

void initialize();

#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
const SSL_METHOD* server_method();
const SSL_METHOD* client_method();
bool set_minimum_tls12(SSL_CTX* context);
bool configure_server_groups(SSL_CTX* context);
// LibreSSL before 2.7 passes the DNS name back for checking after chain validation.
bool set_expected_host(SSL* ssl, const std::string& host, std::string& deferred_host);
X509* peer_certificate(SSL* ssl);
std::string error_string(const std::string& operation);
#endif

} // namespace openssl_compat
