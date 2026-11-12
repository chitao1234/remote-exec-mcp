#pragma once

#include <cstddef>
#include <string>

#include "policy/filesystem_sandbox.h"
#include "transfer/transfer_types.h"

constexpr unsigned long DEFAULT_YIELD_TIME_EXEC_COMMAND_DEFAULT_MS = 10000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_EXEC_COMMAND_MAX_MS = 30000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_EXEC_COMMAND_MIN_MS = 250UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_DEFAULT_MS = 5000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_MAX_MS = 300000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_MIN_MS = 5000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_DEFAULT_MS = 250UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_MAX_MS = 30000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_MIN_MS = 250UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_MAX_WORKER_THREADS = 256UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_MAX_RETAINED_SESSIONS = 64UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_MAX_RETAINED_LISTENERS = 64UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_MAX_UDP_BINDS = 64UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_MAX_ACTIVE_TCP_STREAMS = 1024UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_MAX_TUNNEL_QUEUED_BYTES = 8UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_TUNNEL_IO_TIMEOUT_MS = 30000UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_CONNECT_TIMEOUT_MS = 10000UL;
constexpr unsigned long DEFAULT_HTTP_CONNECTION_IDLE_TIMEOUT_MS = 30000UL;
constexpr unsigned long DEFAULT_TLS_HANDSHAKE_TIMEOUT_MS = 10000UL;
constexpr unsigned long DEFAULT_STDIN_WRITE_TIMEOUT_MS = 30000UL;
constexpr unsigned long DEFAULT_REVERSE_MIN_IDLE_CONNECTIONS = 4UL;
constexpr unsigned long DEFAULT_REVERSE_MAX_CONNECTIONS = 128UL;
constexpr unsigned long DEFAULT_REVERSE_RECONNECT_MS = 1000UL;
constexpr std::size_t DEFAULT_MAX_REQUEST_HEADER_BYTES = 64UL * 1024UL;
constexpr std::size_t DEFAULT_MAX_REQUEST_BODY_BYTES = 512UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_MAX_OPEN_SESSIONS = 64UL;
constexpr unsigned long DEFAULT_EXEC_REPLAY_WINDOW_BYTES = 16UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_EXEC_REPLAY_TOTAL_BYTES = 1024UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_EXEC_OUTPUT_PER_SESSION_BYTES = 16UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_EXEC_OUTPUT_MAX_ENTRIES = 64UL;
constexpr unsigned long DEFAULT_EXEC_OUTPUT_TOTAL_BYTES = 1024UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_EXEC_OUTPUT_TTL_SECONDS = 24UL * 60UL * 60UL;
constexpr std::size_t DEFAULT_MAX_CONNECTIONS = 256UL;
constexpr unsigned long DEFAULT_IO_THREADS = 1UL;
constexpr unsigned long DEFAULT_BLOCKING_WORKERS = 4UL;

enum class ConnectionMode { Listen, Reverse };
enum class Transport { Http, Tls };

struct YieldTimeOperationConfig {
    YieldTimeOperationConfig() : default_ms(0UL), max_ms(0UL), min_ms(0UL) {}

    YieldTimeOperationConfig(
        unsigned long default_ms_value,
        unsigned long max_ms_value,
        unsigned long min_ms_value
    )
        : default_ms(default_ms_value), max_ms(max_ms_value), min_ms(min_ms_value) {}

    unsigned long default_ms;
    unsigned long max_ms;
    unsigned long min_ms;
};

struct YieldTimeConfig {
    YieldTimeConfig()
        : exec_command(
              DEFAULT_YIELD_TIME_EXEC_COMMAND_DEFAULT_MS,
              DEFAULT_YIELD_TIME_EXEC_COMMAND_MAX_MS,
              DEFAULT_YIELD_TIME_EXEC_COMMAND_MIN_MS
          ),
          write_stdin_poll(
              DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_DEFAULT_MS,
              DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_MAX_MS,
              DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_MIN_MS
          ),
          write_stdin_input(
              DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_DEFAULT_MS,
              DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_MAX_MS,
              DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_MIN_MS
          ) {}

    YieldTimeOperationConfig exec_command;
    YieldTimeOperationConfig write_stdin_poll;
    YieldTimeOperationConfig write_stdin_input;
};

struct PortForwardLimitConfig {
    PortForwardLimitConfig()
        : max_worker_threads(DEFAULT_PORT_FORWARD_MAX_WORKER_THREADS),
          max_retained_sessions(DEFAULT_PORT_FORWARD_MAX_RETAINED_SESSIONS),
          max_retained_listeners(DEFAULT_PORT_FORWARD_MAX_RETAINED_LISTENERS),
          max_udp_binds(DEFAULT_PORT_FORWARD_MAX_UDP_BINDS),
          max_active_tcp_streams(DEFAULT_PORT_FORWARD_MAX_ACTIVE_TCP_STREAMS),
          max_tunnel_queued_bytes(DEFAULT_PORT_FORWARD_MAX_TUNNEL_QUEUED_BYTES),
          tunnel_io_timeout_ms(DEFAULT_PORT_FORWARD_TUNNEL_IO_TIMEOUT_MS),
          connect_timeout_ms(DEFAULT_PORT_FORWARD_CONNECT_TIMEOUT_MS) {}

    unsigned long max_worker_threads;
    unsigned long max_retained_sessions;
    unsigned long max_retained_listeners;
    unsigned long max_udp_binds;
    unsigned long max_active_tcp_streams;
    unsigned long max_tunnel_queued_bytes;
    unsigned long tunnel_io_timeout_ms;
    unsigned long connect_timeout_ms;
};

struct ExecReplayConfig {
    std::string dir;
    unsigned long window_bytes = DEFAULT_EXEC_REPLAY_WINDOW_BYTES;
    unsigned long total_bytes = DEFAULT_EXEC_REPLAY_TOTAL_BYTES;
};

ExecReplayConfig default_exec_replay_config();

struct DaemonConfig {
    ConnectionMode connection_mode = ConnectionMode::Listen;
    Transport transport = Transport::Http;
    std::string target;
    std::string daemon_id;
    std::string listen_host;
    int listen_port;
    std::string test_bound_addr_file;
    std::string default_workdir;
    std::string windows_posix_root;
    std::string default_shell;
    bool allow_login_shell = true;
    bool allow_exec = true;
    bool allow_apply_patch = true;
    std::string http_auth_bearer_token;
    std::string tls_cert_pem;
    std::string tls_key_pem;
    std::string tls_ca_pem;
    std::string tls_pinned_client_cert_pem;
    unsigned long tls_handshake_timeout_ms = DEFAULT_TLS_HANDSHAKE_TIMEOUT_MS;
    std::string reverse_broker_host;
    int reverse_broker_port = 0;
    Transport reverse_transport = Transport::Http;
    std::string reverse_bearer_token;
    std::string reverse_tls_cert_pem;
    std::string reverse_tls_key_pem;
    std::string reverse_tls_ca_pem;
    std::string reverse_tls_server_name;
    unsigned long reverse_min_idle_connections = DEFAULT_REVERSE_MIN_IDLE_CONNECTIONS;
    unsigned long reverse_max_connections = DEFAULT_REVERSE_MAX_CONNECTIONS;
    unsigned long reverse_reconnect_ms = DEFAULT_REVERSE_RECONNECT_MS;
    std::size_t max_request_header_bytes = DEFAULT_MAX_REQUEST_HEADER_BYTES;
    std::size_t max_request_body_bytes = DEFAULT_MAX_REQUEST_BODY_BYTES;
    unsigned long http_connection_idle_timeout_ms = DEFAULT_HTTP_CONNECTION_IDLE_TIMEOUT_MS;
    unsigned long stdin_write_timeout_ms = DEFAULT_STDIN_WRITE_TIMEOUT_MS;
    TransferLimitConfig transfer_limits = default_transfer_limit_config();
    unsigned long max_open_sessions = DEFAULT_MAX_OPEN_SESSIONS;
    ExecReplayConfig exec_replay = default_exec_replay_config();
    // Empty disables the agent-facing transcript sink on this daemon.
    std::string exec_output_dir;
    unsigned long exec_output_per_session_bytes = DEFAULT_EXEC_OUTPUT_PER_SESSION_BYTES;
    unsigned long exec_output_max_entries = DEFAULT_EXEC_OUTPUT_MAX_ENTRIES;
    unsigned long exec_output_total_bytes = DEFAULT_EXEC_OUTPUT_TOTAL_BYTES;
    unsigned long exec_output_ttl_seconds = DEFAULT_EXEC_OUTPUT_TTL_SECONDS;
    std::size_t max_connections = DEFAULT_MAX_CONNECTIONS;
    unsigned long io_threads = DEFAULT_IO_THREADS;
    unsigned long blocking_workers = DEFAULT_BLOCKING_WORKERS;
    PortForwardLimitConfig port_forward_limits;
    YieldTimeConfig yield_time;
    bool sandbox_configured = false;
    FilesystemSandbox sandbox;
    // Decode and re-encode file tool and patch targets using a detected
    // encoding instead of requiring UTF-8. Off by default.
    bool experimental_apply_patch_target_encoding_autodetect = false;
};

unsigned long resolve_yield_time_ms(
    const YieldTimeOperationConfig& config,
    bool has_requested_ms,
    unsigned long requested_ms
);

DaemonConfig load_config(const std::string& path);
