#pragma once

#include <memory>
#include <string>

#include "core/config.h"
#include "core/stream.h"

class TlsContext;

std::string load_tls_daemon_id(const std::string& certificate_path);

std::shared_ptr<TlsContext> make_tls_server_context(const DaemonConfig& config);
std::shared_ptr<TlsContext> make_tls_client_context(const DaemonConfig& config);
#ifdef REMOTE_EXEC_CPP_TESTING
// Direct TLS transport tests act as a broker, not as a reverse daemon.
std::shared_ptr<TlsContext> make_tls_test_broker_client_context(const DaemonConfig& config);
std::shared_ptr<TlsContext> make_tls_test_broker_server_context(const DaemonConfig& config);
#endif

// Non-blocking TLS streams for the reactor. The caller must already have set
// the socket non-blocking; the handshake advances on read/write attempts.
std::shared_ptr<Stream> make_tls_server_stream(
    UniqueSocket socket,
    const std::shared_ptr<TlsContext>& context
);
std::shared_ptr<Stream> make_tls_client_stream(
    UniqueSocket socket,
    const std::shared_ptr<TlsContext>& context,
    const std::string& server_name
);
