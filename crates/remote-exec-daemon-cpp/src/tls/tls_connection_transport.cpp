#include "tls/tls_connection_transport.h"

#include <stdexcept>

#include "tls/features.h"

#ifndef REMOTE_EXEC_CPP_HAS_TLS

class TlsContext {};

namespace {
std::runtime_error tls_disabled_error() {
    return std::runtime_error("TLS requires a C++ daemon built with a TLS provider");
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
