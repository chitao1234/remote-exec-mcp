#include "platform/platform_macro.h"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>

#include "core/config.h"
#include "core/state_lock.h"
#include "core/stdio_retry.h"
#include "core/text_utils.h"
#include "core/uuid.h"
#include "platform/host_path.h"
#include "platform/path_encoding.h"
#include "platform/path_utils.h"
#include "platform/scoped_file.h"
#include "tls/features.h"
#include "tls/tls_connection_transport.h"

typedef std::map<std::string, std::string> ConfigValues;

static std::string unquote(const std::string& raw) {
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
        return raw.substr(1, raw.size() - 2);
    }
    return raw;
}

template <typename ParseFn>
static std::uint64_t parse_numeric_value(
    const std::string& raw,
    const std::string& key,
    ParseFn parse
) {
    if (raw.empty()) {
        throw std::runtime_error("missing numeric value for " + key);
    }

    errno = 0;
    char* end = nullptr;
    const unsigned long long value = parse(raw.c_str(), &end, 10);
    if (errno == ERANGE || end == raw.c_str() || (end != nullptr && *end != '\0')) {
        throw std::runtime_error("invalid numeric value for " + key + ": " + raw);
    }
    return static_cast<std::uint64_t>(value);
}

static unsigned long parse_unsigned_long(const std::string& raw, const std::string& key) {
    return static_cast<unsigned long>(parse_numeric_value(raw, key, std::strtoul));
}

static unsigned long read_optional_unsigned_long(
    const ConfigValues& values,
    const std::string& key,
    unsigned long fallback
) {
    const ConfigValues::const_iterator it = values.find(key);
    if (it == values.end()) {
        return fallback;
    }
    return parse_unsigned_long(it->second, key);
}

static std::uint64_t parse_uint64(const std::string& raw, const std::string& key) {
    return parse_numeric_value(raw, key, std::strtoull);
}

static std::uint64_t read_optional_uint64(
    const ConfigValues& values,
    const std::string& key,
    std::uint64_t fallback
) {
    const ConfigValues::const_iterator it = values.find(key);
    if (it == values.end()) {
        return fallback;
    }
    return parse_uint64(it->second, key);
}

static std::string read_required_string(const ConfigValues& values, const std::string& key) {
    const ConfigValues::const_iterator it = values.find(key);
    if (it == values.end()) {
        throw std::runtime_error("missing required config key: " + key);
    }
    return it->second;
}

static std::string read_optional_string(
    const ConfigValues& values,
    const std::string& key,
    const std::string& fallback
) {
    const ConfigValues::const_iterator it = values.find(key);
    return it == values.end() ? fallback : it->second;
}

static bool read_optional_bool(const ConfigValues& values, const std::string& key, bool fallback) {
    const ConfigValues::const_iterator it = values.find(key);
    if (it == values.end()) {
        return fallback;
    }
    if (it->second == "true" || it->second == "1" || it->second == "yes") {
        return true;
    }
    if (it->second == "false" || it->second == "0" || it->second == "no") {
        return false;
    }
    throw std::runtime_error("invalid boolean value for " + key + ": " + it->second);
}

static std::size_t read_optional_size_t(
    const ConfigValues& values,
    const std::string& key,
    std::size_t fallback
) {
    const ConfigValues::const_iterator it = values.find(key);
    if (it == values.end()) {
        return fallback;
    }
    const unsigned long value = parse_unsigned_long(it->second, key);
    return static_cast<std::size_t>(value);
}

static std::vector<std::string> split_semicolon_list(const std::string& raw) {
    std::vector<std::string> values;
    std::size_t start = 0;
    while (start <= raw.size()) {
        const std::size_t end = raw.find(';', start);
        const std::string part = trim_ascii(
            raw.substr(start, end == std::string::npos ? std::string::npos : end - start)
        );
        if (!part.empty()) {
            values.push_back(part);
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return values;
}

static std::vector<std::string> read_optional_path_list(
    const ConfigValues& values,
    const std::string& key
) {
    const ConfigValues::const_iterator it = values.find(key);
    if (it == values.end()) {
        return std::vector<std::string>();
    }
    return split_semicolon_list(it->second);
}

static bool has_key_with_prefix(const ConfigValues& values, const std::string& prefix) {
    for (ConfigValues::const_iterator it = values.begin(); it != values.end(); ++it) {
        if (it->first.rfind(prefix, 0) == 0) {
            return true;
        }
    }
    return false;
}

static void validate_yield_time_operation(
    const YieldTimeOperationConfig& config,
    const std::string& key_prefix
) {
    if (config.min_ms > config.max_ms) {
        throw std::runtime_error(
            key_prefix + "_min_ms must be less than or equal to " + key_prefix + "_max_ms"
        );
    }
    if (config.default_ms < config.min_ms || config.default_ms > config.max_ms) {
        throw std::runtime_error(
            key_prefix + "_default_ms must be between " + key_prefix + "_min_ms and " + key_prefix
            + "_max_ms"
        );
    }
}

static YieldTimeOperationConfig read_yield_time_operation(
    const ConfigValues& values,
    const std::string& key_prefix,
    const YieldTimeOperationConfig& defaults
) {
    YieldTimeOperationConfig config;
    config.default_ms =
        read_optional_unsigned_long(values, key_prefix + "_default_ms", defaults.default_ms);
    config.max_ms = read_optional_unsigned_long(values, key_prefix + "_max_ms", defaults.max_ms);
    config.min_ms = read_optional_unsigned_long(values, key_prefix + "_min_ms", defaults.min_ms);
    validate_yield_time_operation(config, key_prefix);
    return config;
}

static void require_positive(std::uint64_t value, const char* key) {
    if (value == 0UL) {
        throw std::runtime_error(std::string(key) + " must be greater than zero");
    }
}

static std::string read_config_text(const std::string& path) {
    ScopedFile input(path_utils::open_file(path, "rb"));
    if (!input.valid()) {
        throw std::runtime_error("unable to open config file: " + path);
    }

    std::string contents;
    char buffer[4096];
    while (true) {
        const std::size_t received = stdio_retry::fread_some(input.get(), buffer, sizeof(buffer));
        if (received > 0U) {
            contents.append(buffer, received);
        }
        if (received < sizeof(buffer)) {
            if (std::ferror(input.get()) != 0) {
                throw std::runtime_error("unable to open config file: " + path);
            }
            break;
        }
    }

    return contents;
}

static ConfigValues parse_config_values(const std::string& text) {
    std::istringstream input_text(text);
    ConfigValues values;
    std::string line;
    while (std::getline(input_text, line)) {
        line = trim_ascii(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') {
            continue;
        }

        const std::size_t equals = line.find('=');
        if (equals == std::string::npos) {
            throw std::runtime_error("invalid config line: " + line);
        }

        const std::string key = trim_ascii(line.substr(0, equals));
        const std::string value = unquote(trim_ascii(line.substr(equals + 1)));
        values[key] = value;
    }
    return values;
}

static int read_listen_port(const ConfigValues& values) {
    const unsigned long listen_port =
        parse_unsigned_long(read_required_string(values, "listen_port"), "listen_port");
    const bool test_bound_addr_file_present = values.find("test_bound_addr_file") != values.end();
    if (listen_port > 65535UL || (listen_port == 0UL && !test_bound_addr_file_present)) {
        throw std::runtime_error("listen_port must be between 1 and 65535");
    }
    return static_cast<int>(listen_port);
}

static Transport parse_transport(const std::string& value, const std::string& key) {
    if (value == "http") {
        return Transport::Http;
    }
    if (value == "tls") {
        return Transport::Tls;
    }
    throw std::runtime_error(key + " must be http or tls");
}

static void require_nonempty_tls_path(const std::string& value, const std::string& key) {
    if (value.empty()) {
        throw std::runtime_error("missing required config key: " + key);
    }
}

static void read_listen_tls_config(const ConfigValues& values, DaemonConfig* config) {
    config->transport =
        parse_transport(read_optional_string(values, "transport", "http"), "transport");
    config->tls_cert_pem = read_optional_string(values, "tls_cert_pem", "");
    config->tls_key_pem = read_optional_string(values, "tls_key_pem", "");
    config->tls_ca_pem = read_optional_string(values, "tls_ca_pem", "");
    config->tls_pinned_client_cert_pem =
        read_optional_string(values, "tls_pinned_client_cert_pem", "");
    config->tls_handshake_timeout_ms = read_optional_unsigned_long(
        values,
        "tls_handshake_timeout_ms",
        DEFAULT_TLS_HANDSHAKE_TIMEOUT_MS
    );
    if (config->transport == Transport::Tls) {
        require_nonempty_tls_path(config->tls_cert_pem, "tls_cert_pem");
        require_nonempty_tls_path(config->tls_key_pem, "tls_key_pem");
        require_nonempty_tls_path(config->tls_ca_pem, "tls_ca_pem");
        if (config->tls_handshake_timeout_ms == 0UL) {
            throw std::runtime_error("tls_handshake_timeout_ms must be greater than zero");
        }
    } else if (!config->tls_cert_pem.empty() || !config->tls_key_pem.empty()
               || !config->tls_ca_pem.empty() || !config->tls_pinned_client_cert_pem.empty()) {
        throw std::runtime_error("TLS certificate settings require transport = tls");
    }
}

static void read_reverse_tls_config(const ConfigValues& values, DaemonConfig* config) {
    config->reverse_transport = parse_transport(
        read_optional_string(values, "reverse_transport", "http"),
        "reverse_transport"
    );
    config->reverse_tls_cert_pem = read_optional_string(values, "reverse_tls_cert_pem", "");
    config->reverse_tls_key_pem = read_optional_string(values, "reverse_tls_key_pem", "");
    config->reverse_tls_ca_pem = read_optional_string(values, "reverse_tls_ca_pem", "");
    config->reverse_tls_server_name = read_optional_string(values, "reverse_tls_server_name", "");
    config->reverse_tls_verify_server_name =
        read_optional_bool(values, "reverse_tls_verify_server_name", false);
    config->reverse_tls_pinned_server_cert_pem =
        read_optional_string(values, "reverse_tls_pinned_server_cert_pem", "");
    if (config->reverse_transport == Transport::Tls) {
        require_nonempty_tls_path(config->reverse_tls_cert_pem, "reverse_tls_cert_pem");
        require_nonempty_tls_path(config->reverse_tls_key_pem, "reverse_tls_key_pem");
        require_nonempty_tls_path(config->reverse_tls_ca_pem, "reverse_tls_ca_pem");
        config->tls_handshake_timeout_ms = read_optional_unsigned_long(
            values,
            "tls_handshake_timeout_ms",
            DEFAULT_TLS_HANDSHAKE_TIMEOUT_MS
        );
        if (config->tls_handshake_timeout_ms == 0UL) {
            throw std::runtime_error("tls_handshake_timeout_ms must be greater than zero");
        }
        if (config->reverse_tls_verify_server_name && config->reverse_tls_server_name.empty()) {
            throw std::runtime_error(
                "reverse_tls_server_name is required when reverse_tls_verify_server_name is true"
            );
        }
        if (!config->reverse_tls_verify_server_name && !config->reverse_tls_server_name.empty()) {
            throw std::runtime_error(
                "reverse_tls_server_name requires reverse_tls_verify_server_name = true"
            );
        }
    } else if (!config->reverse_tls_cert_pem.empty() || !config->reverse_tls_key_pem.empty()
               || !config->reverse_tls_ca_pem.empty() || !config->reverse_tls_server_name.empty()
               || config->reverse_tls_verify_server_name
               || !config->reverse_tls_pinned_server_cert_pem.empty()) {
        throw std::runtime_error(
            "reverse TLS certificate settings require reverse_transport = tls"
        );
    }
}

static PortForwardLimitConfig read_port_forward_limits(const ConfigValues& values) {
    PortForwardLimitConfig limits;
    limits.max_udp_binds =
        read_optional_unsigned_long(values, "port_forward_max_udp_binds", limits.max_udp_binds);
    limits.max_active_tcp_streams = read_optional_unsigned_long(
        values,
        "port_forward_max_active_tcp_streams",
        limits.max_active_tcp_streams
    );
    limits.max_tunnel_queued_bytes = read_optional_unsigned_long(
        values,
        "port_forward_max_tunnel_queued_bytes",
        limits.max_tunnel_queued_bytes
    );
    limits.connect_timeout_ms = read_optional_unsigned_long(
        values,
        "port_forward_connect_timeout_ms",
        limits.connect_timeout_ms
    );
    return limits;
}

static void validate_port_forward_limits(const PortForwardLimitConfig& limits) {
    require_positive(limits.max_udp_binds, "port_forward_max_udp_binds");
    require_positive(limits.max_active_tcp_streams, "port_forward_max_active_tcp_streams");
    require_positive(limits.max_tunnel_queued_bytes, "port_forward_max_tunnel_queued_bytes");
    require_positive(limits.connect_timeout_ms, "port_forward_connect_timeout_ms");
}

static YieldTimeConfig read_yield_time_config(const ConfigValues& values) {
    YieldTimeConfig config;
    config.exec_command =
        read_yield_time_operation(values, "yield_time_exec_command", config.exec_command);
    config.write_stdin_poll =
        read_yield_time_operation(values, "yield_time_write_stdin_poll", config.write_stdin_poll);
    config.write_stdin_input =
        read_yield_time_operation(values, "yield_time_write_stdin_input", config.write_stdin_input);
    return config;
}

static TransferLimitConfig read_transfer_limits(const ConfigValues& values) {
    TransferLimitConfig limits = default_transfer_limit_config();
    limits.max_archive_bytes =
        read_optional_uint64(values, "transfer_max_archive_bytes", limits.max_archive_bytes);
    limits.max_entry_bytes =
        read_optional_uint64(values, "transfer_max_entry_bytes", limits.max_entry_bytes);
    limits.max_entries = read_optional_uint64(values, "transfer_max_entries", limits.max_entries);
    limits.max_path_bytes =
        read_optional_uint64(values, "transfer_max_path_bytes", limits.max_path_bytes);
    return limits;
}

static void validate_transfer_limits(const TransferLimitConfig& limits) {
    require_positive(limits.max_archive_bytes, "transfer_max_archive_bytes");
    require_positive(limits.max_entry_bytes, "transfer_max_entry_bytes");
    require_positive(limits.max_entries, "transfer_max_entries");
    require_positive(limits.max_path_bytes, "transfer_max_path_bytes");
    if (limits.max_entry_bytes > limits.max_archive_bytes) {
        throw std::runtime_error(
            "transfer_max_entry_bytes must be less than or equal to transfer_max_archive_bytes"
        );
    }
}

static void validate_existing_directory(const std::string& path, const std::string& key) {
    path_utils::PathMetadata metadata;
    if (!path_utils::path_metadata(path, &metadata)) {
        throw std::runtime_error(key + " `" + path + "` does not exist");
    }
    if (!metadata.is_directory) {
        throw std::runtime_error(key + " `" + path + "` must be a directory");
    }
}

static FilesystemSandbox read_sandbox(const ConfigValues& values) {
    FilesystemSandbox sandbox;
    sandbox.exec_cwd.allow_present = values.find("sandbox_exec_cwd_allow") != values.end();
    sandbox.exec_cwd.allow = read_optional_path_list(values, "sandbox_exec_cwd_allow");
    sandbox.exec_cwd.deny = read_optional_path_list(values, "sandbox_exec_cwd_deny");
    sandbox.read.allow_present = values.find("sandbox_read_allow") != values.end();
    sandbox.read.allow = read_optional_path_list(values, "sandbox_read_allow");
    sandbox.read.deny = read_optional_path_list(values, "sandbox_read_deny");
    sandbox.write.allow_present = values.find("sandbox_write_allow") != values.end();
    sandbox.write.allow = read_optional_path_list(values, "sandbox_write_allow");
    sandbox.write.deny = read_optional_path_list(values, "sandbox_write_deny");
    return sandbox;
}

static void validate_daemon_config(const DaemonConfig& config) {
    validate_existing_directory(config.default_workdir, "default_workdir");
    if (config.connection_mode == ConnectionMode::Listen && config.listen_port == 0
        && config.test_bound_addr_file.empty()) {
        throw std::runtime_error("listen_port = 0 requires test_bound_addr_file");
    }
    require_positive(config.stdin_write_timeout_ms, "stdin_write_timeout_ms");
    require_positive(config.request_timeout_ms, "request_timeout_ms");
    require_positive(config.max_open_sessions, "max_open_sessions");
    if (config.exec_replay.storage == ExecReplayStorage::File && config.exec_replay.dir.empty()) {
        throw std::runtime_error("exec_replay_dir must not be empty");
    }
    require_positive(config.exec_replay.window_bytes, "exec_replay_window_bytes");
    if (config.exec_replay.window_bytes > MAX_FILE_OFFSET - 3U) {
        throw std::runtime_error("exec_replay_window_bytes is too large for file offsets");
    }
    require_positive(config.exec_replay.total_bytes, "exec_replay_total_bytes");
    if (config.exec_replay.window_bytes
        > config.exec_replay.total_bytes / config.max_open_sessions) {
        throw std::runtime_error(
            "exec_replay_window_bytes * max_open_sessions must not exceed "
            "exec_replay_total_bytes"
        );
    }
    if (config.exec_replay.storage == ExecReplayStorage::Memory
        && !config.exec_output_dir.empty()) {
        throw std::runtime_error(
            "memory exec replay cannot be combined with the daemon exec output store"
        );
    }
#ifndef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    if (!config.exec_output_dir.empty()) {
        throw std::runtime_error("exec_output_dir requires a daemon built with TRANSCRIPT_SINK=on");
    }
#else
    if (!config.exec_output_dir.empty()) {
        if (config.exec_output_per_session_bytes == 0UL || config.exec_output_max_entries == 0UL
            || config.exec_output_total_bytes == 0UL) {
            throw std::runtime_error("exec_output byte and entry limits must be greater than zero");
        }
    }
#endif
    require_positive(config.max_connections, "max_connections");
    require_positive(config.io_threads, "io_threads");
    require_positive(config.blocking_workers, "blocking_workers");
    validate_port_forward_limits(config.port_forward_limits);
    validate_transfer_limits(config.transfer_limits);
}

namespace {

void write_text(const std::string& path, const std::string& text) {
    FILE* file = path_utils::open_file(path, "wb");
    if (file == nullptr) {
        throw std::runtime_error("unable to write config " + path);
    }
    const std::size_t written = std::fwrite(text.data(), 1U, text.size(), file);
    const bool failed = written != text.size() || std::ferror(file) != 0;
    std::fclose(file);
    if (failed) {
        throw std::runtime_error("unable to write config " + path);
    }
}

void ensure_daemon_id(
    const std::string& path,
    std::string& text,
    DaemonConfig* config,
    const std::string& initial_id
) {
    if (!config->daemon_id.empty()) {
        return;
    }
    // load_config holds the identity lock and already applied the parser's
    // last-key-wins rule. Edit that exact original value without rebuilding
    // unrelated lines or changing any of their line terminators.
    std::size_t value_at = std::string::npos;
    std::size_t insertion_at = text.size();
    bool leading = true;
    std::string newline = "\n";
    const auto first_lf = text.find('\n');
    if (first_lf != std::string::npos && first_lf && text[first_lf - 1U] == '\r')
        newline = "\r\n";
    for (std::size_t start = 0U; start < text.size();) {
        const auto lf = text.find('\n', start);
        const auto end = lf == std::string::npos ? text.size() : lf;
        const auto line = text.substr(start, end - start);
        const auto trimmed = trim_ascii(line);
        if (!trimmed.empty() && trimmed[0] != '#' && trimmed[0] != ';') {
            if (leading) {
                insertion_at = start;
                leading = false;
            }
            const auto equals = line.find('=');
            if (equals != std::string::npos && trim_ascii(line.substr(0U, equals)) == "daemon_id") {
                const auto raw_value = line.substr(equals + 1U);
                const auto value = trim_ascii(raw_value);
                // The last occurrence is the one parse_config_values used.
                value_at = std::string::npos;
                if (unquote(value).empty()) {
                    const auto content = raw_value.find_first_not_of(" \t\r\n");
                    value_at = start + equals + 1U;
                    if (content != std::string::npos)
                        value_at += content + (value == "\"\"" ? 1U : 0U);
                    else {
                        // Keep all whitespace after '=' and exclude the CR of
                        // a CRLF terminator from the insertion position.
                        value_at = end - (end > start && text[end - 1U] == '\r' ? 1U : 0U);
                    }
                }
            }
        }
        if (lf == std::string::npos)
            break;
        start = lf + 1U;
    }
    const std::string daemon_id = initial_id.empty() ? generate_uuid() : initial_id;
    if (value_at != std::string::npos)
        text.insert(value_at, daemon_id);
    else
        text.insert(insertion_at, "daemon_id = " + daemon_id + newline);
    write_text(path, text);
    config->daemon_id = daemon_id;
}

} // namespace

DaemonConfig load_config(const std::string& path) {
    if (lowercase_ascii(path_utils::leaf_name(path)) == "identity.lck") {
        throw std::runtime_error("identity.lck is reserved for the config identity lock");
    }
    // Configs in one directory share a short-lived writeback lock. Its name
    // remains 8.3 even when the chosen config filename is already eight bytes.
    FileLock config_lock(path_utils::join_path(path_utils::parent_directory(path), "identity.lck"));
    auto text = read_config_text(path);
    const auto values = parse_config_values(text);
    DaemonConfig config;
    config.posix_filename_encoding =
        path_encoding::resolve_codeset(read_optional_string(values, "posix_filename_encoding", ""));
    const std::string connection_mode_str =
        read_optional_string(values, "connection_mode", "listen");
    if (connection_mode_str != "listen" && connection_mode_str != "reverse") {
        throw std::runtime_error("connection_mode must be listen or reverse");
    }
    config.connection_mode =
        connection_mode_str == "reverse" ? ConnectionMode::Reverse : ConnectionMode::Listen;
    config.target = read_required_string(values, "target");
    config.reverse_route = read_optional_string(values, "reverse_route", config.target);
    if (config.reverse_route.empty())
        throw std::runtime_error("reverse_route must not be empty");
    config.daemon_id = read_optional_string(values, "daemon_id", "");
    std::string initial_id;
#ifdef REMOTE_EXEC_CPP_HAS_TLS
    if (config.daemon_id.empty()) {
        const bool reverse = config.connection_mode == ConnectionMode::Reverse;
        if (read_optional_string(values, reverse ? "reverse_transport" : "transport", "http")
            == "tls") {
            const auto certificate = path_encoding::to_native_path(
                read_optional_string(values, reverse ? "reverse_tls_cert_pem" : "tls_cert_pem", ""),
                config.posix_filename_encoding
            );
            ScopedFile pem(path_utils::open_file(certificate, "rb"));
            if (pem.valid())
                initial_id = load_tls_daemon_id(certificate);
        }
    }
#endif
    ensure_daemon_id(path, text, &config, initial_id);
    if (!is_canonical_uuid(config.daemon_id)) {
        throw std::runtime_error("daemon_id must be a lowercase, hyphenated UUID");
    }
    config.state_dir = read_optional_string(values, "state_dir", "");
    config.allowed_brokers = read_optional_path_list(values, "allowed_brokers");
    const bool allowed_brokers_configured = values.find("allowed_brokers") != values.end();
    if (allowed_brokers_configured && config.allowed_brokers.empty()) {
        throw std::runtime_error("allowed_brokers must not be empty; omit it to allow all brokers");
    }
    for (std::size_t i = 0; i < config.allowed_brokers.size(); ++i) {
        if (!is_canonical_uuid(config.allowed_brokers[i])) {
            throw std::runtime_error("allowed_brokers entries must be lowercase, hyphenated UUIDs");
        }
    }
    config.expected_broker_id = read_optional_string(values, "expected_broker_id", "");
    if (values.find("expected_broker_id") != values.end() && config.expected_broker_id.empty()) {
        throw std::runtime_error("expected_broker_id must not be empty");
    }
    if (!config.expected_broker_id.empty() && !is_canonical_uuid(config.expected_broker_id)) {
        throw std::runtime_error("expected_broker_id must be a lowercase, hyphenated UUID");
    }
    config.max_sessions_per_broker =
        read_optional_unsigned_long(values, "max_sessions_per_broker", DEFAULT_MAX_OPEN_SESSIONS);
    config.liveness_interval_ms =
        read_optional_unsigned_long(values, "liveness_interval_ms", 10000UL);
    config.liveness_timeout_ms =
        read_optional_unsigned_long(values, "liveness_timeout_ms", 10000UL);
    config.liveness_missed_pongs =
        read_optional_unsigned_long(values, "liveness_missed_pongs", 3UL);
    config.broker_disconnect_ttl_seconds =
        read_optional_unsigned_long(values, "broker_disconnect_ttl_seconds", 3600UL);
    if (config.liveness_interval_ms == 0UL || config.liveness_timeout_ms == 0UL
        || config.liveness_missed_pongs == 0UL || config.broker_disconnect_ttl_seconds == 0UL
        || static_cast<std::uint64_t>(config.broker_disconnect_ttl_seconds)
               > std::numeric_limits<std::uint64_t>::max() / 1000U) {
        throw std::runtime_error(
            "liveness settings and broker_disconnect_ttl_seconds must be positive"
        );
    }
    config.max_forward_streams_per_broker =
        read_optional_unsigned_long(values, "max_forward_streams_per_broker", 256UL);
    config.max_transcript_bytes_per_broker =
        read_optional_uint64(values, "max_transcript_bytes_per_broker", 1073741824UL);
    if (config.max_sessions_per_broker == 0UL || config.max_forward_streams_per_broker == 0UL
        || config.max_transcript_bytes_per_broker == 0UL) {
        throw std::runtime_error("per-broker limits must be greater than zero");
    }
    if (config.connection_mode == ConnectionMode::Listen) {
        config.listen_host = read_required_string(values, "listen_host");
        config.listen_port = read_listen_port(values);
        read_listen_tls_config(values, &config);
    } else {
        config.reverse_broker_host = read_required_string(values, "reverse_broker_host");
        config.reverse_broker_port = static_cast<int>(parse_unsigned_long(
            read_required_string(values, "reverse_broker_port"),
            "reverse_broker_port"
        ));
        config.reverse_broker_alternative_addresses =
            read_optional_path_list(values, "reverse_broker_alternative_addresses");
        read_reverse_tls_config(values, &config);
        config.reverse_allow_insecure_http =
            read_optional_bool(values, "reverse_allow_insecure_http", false);
        if (config.reverse_transport == Transport::Http && !config.reverse_allow_insecure_http) {
            throw std::runtime_error(
                "reverse plain transport requires reverse_allow_insecure_http = true"
            );
        }
        config.reverse_connect_timeout_ms = read_optional_unsigned_long(
            values,
            "reverse_connect_timeout_ms",
            DEFAULT_REVERSE_CONNECT_TIMEOUT_MS
        );
        config.reverse_registration_timeout_ms = read_optional_unsigned_long(
            values,
            "reverse_registration_timeout_ms",
            DEFAULT_REVERSE_REGISTRATION_TIMEOUT_MS
        );
        if (config.reverse_connect_timeout_ms == 0UL) {
            throw std::runtime_error("reverse_connect_timeout_ms must be greater than zero");
        }
        if (config.reverse_registration_timeout_ms == 0UL) {
            throw std::runtime_error("reverse_registration_timeout_ms must be greater than zero");
        }
        config.reverse_reconnect_ms = read_optional_unsigned_long(
            values,
            "reverse_reconnect_ms",
            DEFAULT_REVERSE_RECONNECT_MS
        );
        if (config.reverse_broker_port <= 0 || config.reverse_broker_port > 65535) {
            throw std::runtime_error("reverse_broker_port must be between 1 and 65535");
        }
    }
    config.test_bound_addr_file = read_optional_string(values, "test_bound_addr_file", "");
    config.windows_posix_root = read_optional_string(values, "windows_posix_root", "");
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    if (!config.windows_posix_root.empty()) {
        std::string root;
        if (!host_path::resolve_absolute_input(config.windows_posix_root, "", &root))
            throw std::runtime_error("windows_posix_root must be an absolute path");
        config.windows_posix_root.swap(root);
    }
#endif
    const std::string configured_workdir = path_encoding::to_native_path(
        read_required_string(values, "default_workdir"),
        config.posix_filename_encoding
    );
    std::string resolved_workdir;
    if (host_path::resolve_absolute_input(
            configured_workdir,
            config.windows_posix_root,
            &resolved_workdir
        )) {
        config.default_workdir = resolved_workdir;
    } else {
        config.default_workdir = configured_workdir;
    }
    config.default_shell = read_optional_string(values, "default_shell", "");
    config.allow_login_shell = read_optional_bool(values, "allow_login_shell", true);
    config.allow_exec = read_optional_bool(values, "allow_exec", true);
    config.allow_apply_patch = read_optional_bool(values, "allow_apply_patch", true);
    config.experimental_apply_patch_target_encoding_autodetect =
        read_optional_bool(values, "experimental_apply_patch_target_encoding_autodetect", false);
    config.stdin_write_timeout_ms = read_optional_unsigned_long(
        values,
        "stdin_write_timeout_ms",
        DEFAULT_STDIN_WRITE_TIMEOUT_MS
    );
    config.request_timeout_ms =
        read_optional_unsigned_long(values, "request_timeout_ms", DEFAULT_REQUEST_TIMEOUT_MS);
    config.transfer_limits = read_transfer_limits(values);
    config.max_open_sessions =
        read_optional_unsigned_long(values, "max_open_sessions", DEFAULT_MAX_OPEN_SESSIONS);
    config.exec_replay = default_exec_replay_config();
    const std::string replay_storage = read_optional_string(values, "exec_replay_storage", "file");
    if (replay_storage == "memory") {
        config.exec_replay.storage = ExecReplayStorage::Memory;
    } else if (replay_storage != "file") {
        throw std::runtime_error("exec_replay_storage must be `file` or `memory`");
    }
    if (values.find("exec_replay_dir") != values.end()) {
        config.exec_replay.dir = path_encoding::to_native_path(
            read_optional_string(values, "exec_replay_dir", ""),
            config.posix_filename_encoding
        );
    }
    config.exec_replay.window_bytes = read_optional_uint64(
        values,
        "exec_replay_window_bytes",
        config.exec_replay.storage == ExecReplayStorage::Memory
            ? DEFAULT_MEMORY_EXEC_REPLAY_WINDOW_BYTES
            : DEFAULT_EXEC_REPLAY_WINDOW_BYTES
    );
    config.exec_replay.total_bytes =
        read_optional_uint64(values, "exec_replay_total_bytes", DEFAULT_EXEC_REPLAY_TOTAL_BYTES);
    config.exec_output_dir = read_optional_string(values, "exec_output_dir", "");
    config.exec_output_per_session_bytes = read_optional_uint64(
        values,
        "exec_output_per_session_bytes",
        DEFAULT_EXEC_OUTPUT_PER_SESSION_BYTES
    );
    config.exec_output_max_entries = read_optional_unsigned_long(
        values,
        "exec_output_max_entries",
        DEFAULT_EXEC_OUTPUT_MAX_ENTRIES
    );
    config.exec_output_total_bytes =
        read_optional_uint64(values, "exec_output_total_bytes", DEFAULT_EXEC_OUTPUT_TOTAL_BYTES);
    config.exec_output_ttl_seconds = read_optional_unsigned_long(
        values,
        "exec_output_ttl_seconds",
        DEFAULT_EXEC_OUTPUT_TTL_SECONDS
    );
    config.max_connections =
        read_optional_size_t(values, "max_connections", DEFAULT_MAX_CONNECTIONS);
    config.io_threads = read_optional_unsigned_long(values, "io_threads", DEFAULT_IO_THREADS);
    config.blocking_workers =
        read_optional_unsigned_long(values, "blocking_workers", DEFAULT_BLOCKING_WORKERS);
    config.port_forward_limits = read_port_forward_limits(values);
    config.yield_time = read_yield_time_config(values);
    config.sandbox_configured = has_key_with_prefix(values, "sandbox_");
    config.sandbox = read_sandbox(values);
    // Config text is UTF-8. Explicit filesystem settings cross into native
    // paths here once; defaults obtained from the OS remain native already.
    for (std::string* configured_path :
         {&config.state_dir,
          &config.default_shell,
          &config.test_bound_addr_file,
          &config.exec_output_dir,
          &config.tls_cert_pem,
          &config.tls_key_pem,
          &config.tls_ca_pem,
          &config.tls_pinned_client_cert_pem,
          &config.reverse_tls_cert_pem,
          &config.reverse_tls_key_pem,
          &config.reverse_tls_ca_pem,
          &config.reverse_tls_pinned_server_cert_pem}) {
        *configured_path =
            path_encoding::to_native_path(*configured_path, config.posix_filename_encoding);
    }
    validate_daemon_config(config);
    return config;
}
