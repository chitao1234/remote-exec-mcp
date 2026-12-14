#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "policy/filesystem_sandbox.h"
#include "transfer/transfer_types.h"

constexpr unsigned long DEFAULT_YIELD_TIME_EXEC_COMMAND_DEFAULT_MS = 10000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_EXEC_COMMAND_MAX_MS = 300000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_EXEC_COMMAND_MIN_MS = 250UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_DEFAULT_MS = 5000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_MAX_MS = 300000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_MIN_MS = 5000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_DEFAULT_MS = 250UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_MAX_MS = 300000UL;
constexpr unsigned long DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_MIN_MS = 250UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_MAX_UDP_BINDS = 64UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_MAX_ACTIVE_TCP_STREAMS = 1024UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_MAX_TUNNEL_QUEUED_BYTES = 8UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_PORT_FORWARD_CONNECT_TIMEOUT_MS = 10000UL;
constexpr unsigned long DEFAULT_TLS_HANDSHAKE_TIMEOUT_MS = 10000UL;
constexpr unsigned long DEFAULT_STDIN_WRITE_TIMEOUT_MS = 30000UL;
constexpr unsigned long DEFAULT_REQUEST_TIMEOUT_MS = 300000UL;
constexpr unsigned long DEFAULT_REVERSE_CONNECT_TIMEOUT_MS = 15000UL;
constexpr unsigned long DEFAULT_REVERSE_REGISTRATION_TIMEOUT_MS = 15000UL;
constexpr unsigned long DEFAULT_REVERSE_RECONNECT_MS = 1000UL;
constexpr unsigned long DEFAULT_MAX_OPEN_SESSIONS = 64UL;
constexpr unsigned long DEFAULT_EXEC_REPLAY_WINDOW_BYTES = 16UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_MEMORY_EXEC_REPLAY_WINDOW_BYTES = 256UL * 1024UL;
constexpr unsigned long DEFAULT_EXEC_REPLAY_TOTAL_BYTES = 1024UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_EXEC_OUTPUT_PER_SESSION_BYTES = 16UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_EXEC_OUTPUT_MAX_ENTRIES = 64UL;
constexpr unsigned long DEFAULT_EXEC_OUTPUT_TOTAL_BYTES = 1024UL * 1024UL * 1024UL;
constexpr unsigned long DEFAULT_EXEC_OUTPUT_TTL_SECONDS = 24UL * 60UL * 60UL;
constexpr std::size_t DEFAULT_MAX_CONNECTIONS = 256UL;
constexpr unsigned long DEFAULT_IO_THREADS = 1UL;
constexpr unsigned long DEFAULT_BLOCKING_WORKERS = 16UL;

enum class ConnectionMode : std::uint8_t { Listen, Reverse };
enum class Transport : std::uint8_t { Http, Tls };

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
        : max_udp_binds(DEFAULT_PORT_FORWARD_MAX_UDP_BINDS),
          max_active_tcp_streams(DEFAULT_PORT_FORWARD_MAX_ACTIVE_TCP_STREAMS),
          max_tunnel_queued_bytes(DEFAULT_PORT_FORWARD_MAX_TUNNEL_QUEUED_BYTES),
          connect_timeout_ms(DEFAULT_PORT_FORWARD_CONNECT_TIMEOUT_MS) {}

    unsigned long max_udp_binds;
    unsigned long max_active_tcp_streams;
    unsigned long max_tunnel_queued_bytes;
    unsigned long connect_timeout_ms;
};

enum class ExecReplayStorage : std::uint8_t { File, Memory };

struct ExecReplayConfig {
    ExecReplayStorage storage = ExecReplayStorage::File;
    std::string dir;
    std::uint64_t window_bytes = DEFAULT_EXEC_REPLAY_WINDOW_BYTES;
    std::uint64_t total_bytes = DEFAULT_EXEC_REPLAY_TOTAL_BYTES;
};

ExecReplayConfig default_exec_replay_config();

struct DaemonConfig {
    // Keep wider scalar fields before pointer-owning and compact members to
    // reduce padding on the supported 32-bit and 64-bit ABIs.
    unsigned long tls_handshake_timeout_ms = DEFAULT_TLS_HANDSHAKE_TIMEOUT_MS;
    unsigned long reverse_connect_timeout_ms = DEFAULT_REVERSE_CONNECT_TIMEOUT_MS;
    unsigned long reverse_registration_timeout_ms = DEFAULT_REVERSE_REGISTRATION_TIMEOUT_MS;
    unsigned long reverse_reconnect_ms = DEFAULT_REVERSE_RECONNECT_MS;
    unsigned long stdin_write_timeout_ms = DEFAULT_STDIN_WRITE_TIMEOUT_MS;
    unsigned long request_timeout_ms = DEFAULT_REQUEST_TIMEOUT_MS;
    unsigned long liveness_interval_ms = 10000UL;
    unsigned long liveness_timeout_ms = 10000UL;
    unsigned long liveness_missed_pongs = 3UL;
    unsigned long broker_disconnect_ttl_seconds = 3600UL;
    unsigned long max_open_sessions = DEFAULT_MAX_OPEN_SESSIONS;
    unsigned long max_sessions_per_broker = DEFAULT_MAX_OPEN_SESSIONS;
    unsigned long max_forward_streams_per_broker = 256UL;
    std::uint64_t max_transcript_bytes_per_broker = 1073741824UL;
    std::uint64_t exec_output_per_session_bytes = DEFAULT_EXEC_OUTPUT_PER_SESSION_BYTES;
    unsigned long exec_output_max_entries = DEFAULT_EXEC_OUTPUT_MAX_ENTRIES;
    std::uint64_t exec_output_total_bytes = DEFAULT_EXEC_OUTPUT_TOTAL_BYTES;
    unsigned long exec_output_ttl_seconds = DEFAULT_EXEC_OUTPUT_TTL_SECONDS;
    std::size_t max_connections = DEFAULT_MAX_CONNECTIONS;
    unsigned long io_threads = DEFAULT_IO_THREADS;
    unsigned long blocking_workers = DEFAULT_BLOCKING_WORKERS;

    std::vector<std::string> reverse_broker_alternative_addresses;
    std::vector<std::string> allowed_brokers;

    std::string target;
    std::string daemon_id;
    std::string state_dir;
    std::string listen_host;
    std::string test_bound_addr_file;
    std::string default_workdir;
    std::string windows_posix_root;
    std::string default_shell;
    std::string tls_cert_pem;
    std::string tls_key_pem;
    std::string tls_ca_pem;
    std::string tls_pinned_client_cert_pem;
    std::string reverse_broker_host;
    std::string reverse_route;
    std::string reverse_tls_cert_pem;
    std::string reverse_tls_key_pem;
    std::string reverse_tls_ca_pem;
    std::string reverse_tls_server_name;
    std::string reverse_tls_pinned_server_cert_pem;
    std::string expected_broker_id;
    // Empty disables the agent-facing transcript sink on this daemon.
    std::string exec_output_dir;
    // Resolved once at config load; internal paths use this native codeset.
    std::string posix_filename_encoding = "UTF-8";

    TransferLimitConfig transfer_limits = default_transfer_limit_config();
    PortForwardLimitConfig port_forward_limits;
    YieldTimeConfig yield_time;
    FilesystemSandbox sandbox;
    ExecReplayConfig exec_replay = default_exec_replay_config();

    int listen_port = 0;
    int reverse_broker_port = 0;
    ConnectionMode connection_mode = ConnectionMode::Listen;
    Transport transport = Transport::Http;
    Transport reverse_transport = Transport::Http;

    bool allow_login_shell = true;
    bool allow_exec = true;
    bool allow_apply_patch = true;
    bool reverse_allow_insecure_http = false;
    bool reverse_tls_verify_server_name = false;
    bool sandbox_configured = false;
    // Decode and re-encode file tool and patch targets using a detected
    // encoding instead of requiring UTF-8. Off by default.
    bool experimental_apply_patch_target_encoding_autodetect = false;
};

DaemonConfig load_config(const std::string& path);
