#include "platform/platform_macro.h"
#include "test_assert.h"
#include <algorithm>
#include <cstdio>
#include <exception>
#include <fstream>
#include <limits>
#include <utility>
#include <vector>
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <unistd.h>
#endif
#include <string>

#include "core/config.h"
#include "core/state_lock.h"
#include "core/state_paths.h"
#include "platform/path_encoding.h"
#include "platform/path_utils.h"
#include "platform/scoped_file.h"
#include "test_contract_fixtures.h"
#include "test_filesystem.h"
#include "tls/features.h"

namespace fs = test_fs;

static void write_text(const fs::path& path, const std::string& value) {
    fs::write_file_bytes(path, value);
}

static std::string quote_config_value(const std::string& value) {
    return "\"" + value + "\"";
}

static std::string minimal_config_text(const fs::path& default_workdir) {
    return "target = builder-cpp\n"
           "listen_host = 0.0.0.0\n"
           "listen_port = 8181\n"
           "default_workdir = "
           + quote_config_value(default_workdir.string()) + "\n";
}

static void assert_shared_short_config_lock(const fs::path& root, const fs::path& workdir) {
    const auto directory = root / "short";
    fs::create_directories(directory);
    const auto one = directory / "first.ini";
    const auto two = directory / "second.ini";
    write_text(one, minimal_config_text(workdir));
    write_text(two, minimal_config_text(workdir));
    const auto first = load_config(one.string());
    const auto second = load_config(two.string());
    TEST_ASSERT_NE((first.daemon_id), (second.daemon_id));
    TEST_ASSERT_EQ((load_config(one.string()).daemon_id), (first.daemon_id));
    TEST_ASSERT_EQ((load_config(two.string()).daemon_id), (second.daemon_id));
    TEST_ASSERT_EQ((fs::exists(directory / "identity.lck")), (file_locks_enabled()));
    TEST_ASSERT_EQ(
        (path_utils::read_directory_entries(directory.string()).size()),
        ((file_locks_enabled() ? 3U : 2U))
    );

    for (const auto& name : {"identity.lck", "IDENTITY.LCK"}) {
        const auto reserved = directory / name;
        const auto text = minimal_config_text(workdir);
        write_text(reserved, text);
        bool rejected = false;
        try {
            (void)load_config(reserved.string());
        } catch (const std::runtime_error& error) {
            rejected = std::string(error.what()).find("reserved") != std::string::npos;
        }
        TEST_ASSERT(rejected);
        TEST_ASSERT_EQ((fs::read_file_bytes(reserved)), (text));
    }
}

static void assert_identity_writeback_preserves_original_bytes(
    const fs::path& root,
    const fs::path& default_workdir
) {
    const auto lf = minimal_config_text(default_workdir);
    std::string crlf;
    for (const char ch : lf)
        crlf += ch == '\n' ? "\r\n" : std::string(1U, ch);
    const std::string marker = "@generated-id@";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"# heading\r\n; comment\r\n\r\n" + crlf,
         "# heading\r\n; comment\r\n\r\ndaemon_id = " + marker + "\r\n" + crlf},
        {"# heading\n\r\n" + crlf.substr(0U, crlf.size() - 2U),
         "# heading\n\r\ndaemon_id = " + marker + "\n" + crlf.substr(0U, crlf.size() - 2U)},
        {crlf + "  daemon_id \t= \t\r\n", crlf + "  daemon_id \t= \t" + marker + "\r\n"},
        {lf + "\tdaemon_id=\"\" \t", lf + "\tdaemon_id=\"" + marker + "\" \t"},
        {crlf + "daemon_id = \t\"\"  \r\n", crlf + "daemon_id = \t\"" + marker + "\"  \r\n"},
        {"daemon_id_backup = preserved\r\n" + lf + "daemon_id=",
         "daemon_id_backup = preserved\r\n" + lf + "daemon_id=" + marker},
        {"# daemon_id = comment\n\n" + lf + "daemon_id_backup = preserved",
         "# daemon_id = comment\n\ndaemon_id = " + marker + "\n" + lf
             + "daemon_id_backup = preserved"},
        {lf + "daemon_id =\n; between\r\ndaemon_id=\"\"",
         lf + "daemon_id =\n; between\r\ndaemon_id=\"" + marker + "\""},
        {lf + "daemon_id = earlier-id\r\ndaemon_id = \r\n",
         lf + "daemon_id = earlier-id\r\ndaemon_id = " + marker + "\r\n"},
        {lf + "daemon_id =\n; trailing comment without newline",
         lf + "daemon_id =" + marker + "\n; trailing comment without newline"},
    };
    unsigned index = 0U;
    for (const auto& sample : cases) {
        const auto path = root / ("identity-format-" + std::to_string(index++) + ".ini");
        write_text(path, sample.first);
        const auto config = load_config(path.string());
        TEST_ASSERT(!config.daemon_id.empty() && config.daemon_id != "earlier-id");
        auto expected = sample.second;
        const auto at = expected.find(marker);
        TEST_ASSERT_NE((at), (std::string::npos));
        expected.replace(at, marker.size(), config.daemon_id);
        TEST_ASSERT_EQ((fs::read_file_bytes(path)), (expected));
        TEST_ASSERT_EQ((load_config(path.string()).daemon_id), (config.daemon_id));
        TEST_ASSERT_EQ((fs::read_file_bytes(path)), (expected));
    }
    const auto duplicate = root / "identity-last-explicit.ini";
    // An explicit final key wins without changing either earlier empty values
    // or similarly named keys, exactly as the ordinary config parser behaves.
    const auto explicit_text = lf
                               + "daemon_id = \"\"\r\n"
                                 "daemon_id_backup = ignored\n"
                                 "daemon_id = 00000000-0000-4000-8000-0000000000a2";
    write_text(duplicate, explicit_text);
    TEST_ASSERT_EQ(
        (load_config(duplicate.string()).daemon_id),
        ("00000000-0000-4000-8000-0000000000a2")
    );
    TEST_ASSERT_EQ((fs::read_file_bytes(duplicate)), (explicit_text));
}

static bool config_rejected(const fs::path& path) {
    try {
        (void)load_config(path.string());
    } catch (...) {
        return true;
    }
    return false;
}

static void assert_config_rejected_with(
    const fs::path& path,
    const std::string& expected_fragment
) {
    std::string error_message;
    try {
        (void)load_config(path.string());
    } catch (const std::exception& error) {
        error_message = error.what();
    }
    if (error_message.empty())
        TEST_FAIL_MESSAGE("config was accepted but expected rejection: " + path.string());
    if (error_message.find(expected_fragment) == std::string::npos) {
        TEST_FAIL_MESSAGE(
            "unexpected config rejection for " + path.string() + ": expected `" + expected_fragment
            + "`, got `" + error_message + "`"
        );
    }
}

struct ConfigRejectionCase {
    std::string name;
    std::string contents;
    std::string error_fragment;
};

static void assert_config_rejection_matrix(const fs::path& root, const fs::path& workdir) {
    std::vector<ConfigRejectionCase> cases = {
        {
            "malformed-line",
            "target builder-cpp\n",
            "invalid config line:",
        },
        {
            "missing-target",
            "listen_host = 127.0.0.1\n"
            "listen_port = 8181\n"
            "default_workdir = "
                + quote_config_value(workdir.string()) + "\n",
            "missing required config key: target",
        },
        {
            "missing-listen-host",
            "target = builder-cpp\n"
            "listen_port = 8181\n"
            "default_workdir = "
                + quote_config_value(workdir.string()) + "\n",
            "missing required config key: listen_host",
        },
        {
            "missing-listen-port",
            "target = builder-cpp\n"
            "listen_host = 127.0.0.1\n"
            "default_workdir = "
                + quote_config_value(workdir.string()) + "\n",
            "missing required config key: listen_port",
        },
        {
            "missing-default-workdir",
            "target = builder-cpp\n"
            "listen_host = 127.0.0.1\n"
            "listen_port = 8181\n",
            "missing required config key: default_workdir",
        },
        {
            "invalid-listen-port-number",
            minimal_config_text(workdir) + "listen_port = 8181x\n",
            "invalid numeric value for listen_port",
        },
        {
            "overflowed-request-timeout",
            minimal_config_text(workdir) + "request_timeout_ms = 18446744073709551616\n",
            "invalid numeric value for request_timeout_ms",
        },
        {
            "invalid-transfer-number",
            minimal_config_text(workdir) + "transfer_max_archive_bytes = 4bytes\n",
            "invalid numeric value for transfer_max_archive_bytes",
        },
        {
            "invalid-login-shell-boolean",
            minimal_config_text(workdir) + "allow_login_shell = TRUE\n",
            "invalid boolean value for allow_login_shell",
        },
        {
            "invalid-exec-boolean",
            minimal_config_text(workdir) + "allow_exec = sometimes\n",
            "invalid boolean value for allow_exec",
        },
        {
            "invalid-connection-mode",
            minimal_config_text(workdir) + "connection_mode = datagram\n",
            "connection_mode must be listen or reverse",
        },
        {
            "invalid-listen-port-range",
            minimal_config_text(workdir) + "listen_port = 70000\n",
            "listen_port must be between 1 and 65535",
        },
        {
            "zero-listen-port-without-test-address",
            minimal_config_text(workdir) + "listen_port = 0\n",
            "listen_port must be between 1 and 65535",
        },
        {
            "zero-listen-port-with-empty-test-address",
            minimal_config_text(workdir)
                + "listen_port = 0\n"
                  "test_bound_addr_file =\n",
            "listen_port = 0 requires test_bound_addr_file",
        },
        {
            "invalid-listen-transport",
            minimal_config_text(workdir) + "transport = quic\n",
            "transport must be http or tls",
        },
        {
            "invalid-replay-storage",
            minimal_config_text(workdir) + "exec_replay_storage = disk\n",
            "exec_replay_storage must be `file` or `memory`",
        },
        {
            "empty-replay-directory",
            minimal_config_text(workdir) + "exec_replay_dir =\n",
            "exec_replay_dir must not be empty",
        },
        {
            "invalid-yield-bounds",
            minimal_config_text(workdir)
                + "yield_time_exec_command_default_ms = 10\n"
                  "yield_time_exec_command_min_ms = 20\n",
            "yield_time_exec_command_default_ms must be between "
            "yield_time_exec_command_min_ms and yield_time_exec_command_max_ms",
        },
        {
            "invalid-transfer-bounds",
            minimal_config_text(workdir)
                + "transfer_max_archive_bytes = 8\n"
                  "transfer_max_entry_bytes = 9\n",
            "transfer_max_entry_bytes must be less than or equal to "
            "transfer_max_archive_bytes",
        },
    };

    const std::string reverse_base = "target = builder-cpp\n"
                                     "connection_mode = reverse\n"
                                     "reverse_broker_host = broker.example.com\n"
                                     "reverse_allow_insecure_http = true\n"
                                     "default_workdir = "
                                     + quote_config_value(workdir.string()) + "\n";
    cases.push_back({
        "missing-reverse-host",
        "target = builder-cpp\n"
        "connection_mode = reverse\n"
        "reverse_broker_port = 9555\n"
        "reverse_allow_insecure_http = true\n"
        "default_workdir = "
            + quote_config_value(workdir.string()) + "\n",
        "missing required config key: reverse_broker_host",
    });
    cases.push_back({
        "missing-reverse-port",
        "target = builder-cpp\n"
        "connection_mode = reverse\n"
        "reverse_broker_host = broker.example.com\n"
        "reverse_allow_insecure_http = true\n"
        "default_workdir = "
            + quote_config_value(workdir.string()) + "\n",
        "missing required config key: reverse_broker_port",
    });
    cases.push_back({
        "invalid-reverse-transport",
        reverse_base + "reverse_broker_port = 9555\nreverse_transport = quic\n",
        "reverse_transport must be http or tls",
    });
    cases.push_back({
        "invalid-reverse-port-number",
        reverse_base + "reverse_broker_port = 9555x\n",
        "invalid numeric value for reverse_broker_port",
    });
    cases.push_back({
        "zero-reverse-port",
        reverse_base + "reverse_broker_port = 0\n",
        "reverse_broker_port must be between 1 and 65535",
    });
    cases.push_back({
        "oversized-reverse-port",
        reverse_base + "reverse_broker_port = 65536\n",
        "reverse_broker_port must be between 1 and 65535",
    });

    const char* zero_limits[][2] = {
        {"stdin_write_timeout_ms", "stdin_write_timeout_ms must be greater than zero"},
        {"request_timeout_ms", "request_timeout_ms must be greater than zero"},
        {"max_open_sessions", "max_open_sessions must be greater than zero"},
        {"max_connections", "max_connections must be greater than zero"},
        {"io_threads", "io_threads must be greater than zero"},
        {"blocking_workers", "blocking_workers must be greater than zero"},
        {"max_sessions_per_broker", "per-broker limits must be greater than zero"},
        {"max_forward_streams_per_broker", "per-broker limits must be greater than zero"},
        {"max_transcript_bytes_per_broker", "per-broker limits must be greater than zero"},
        {"liveness_interval_ms", "liveness settings and broker_disconnect_ttl_seconds"},
        {"liveness_timeout_ms", "liveness settings and broker_disconnect_ttl_seconds"},
        {"liveness_missed_pongs", "liveness settings and broker_disconnect_ttl_seconds"},
        {"broker_disconnect_ttl_seconds", "liveness settings and broker_disconnect_ttl_seconds"},
        {"exec_replay_window_bytes", "exec_replay_window_bytes must be greater than zero"},
        {"exec_replay_total_bytes", "exec_replay_total_bytes must be greater than zero"},
        {"transfer_max_archive_bytes", "transfer_max_archive_bytes must be greater than zero"},
        {"transfer_max_entry_bytes", "transfer_max_entry_bytes must be greater than zero"},
        {"transfer_max_entries", "transfer_max_entries must be greater than zero"},
        {"transfer_max_path_bytes", "transfer_max_path_bytes must be greater than zero"},
        {"port_forward_max_udp_binds", "port_forward_max_udp_binds must be greater than zero"},
        {
            "port_forward_max_active_tcp_streams",
            "port_forward_max_active_tcp_streams must be greater than zero",
        },
        {
            "port_forward_max_tunnel_queued_bytes",
            "port_forward_max_tunnel_queued_bytes must be greater than zero",
        },
        {
            "port_forward_connect_timeout_ms",
            "port_forward_connect_timeout_ms must be greater than zero",
        },
    };
    for (const auto& item : zero_limits) {
        cases.push_back({
            "zero-" + std::string(item[0]),
            minimal_config_text(workdir) + item[0] + " = 0\n",
            item[1],
        });
    }

#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    const fs::path output_dir = root / "rejection-output-store";
    const char* output_limit_keys[] = {
        "exec_output_per_session_bytes",
        "exec_output_max_entries",
        "exec_output_total_bytes",
    };
    for (const auto key : output_limit_keys) {
        cases.push_back({
            "zero-" + std::string(key),
            minimal_config_text(workdir) + "exec_output_dir = "
                + quote_config_value(output_dir.string()) + "\n" + key + " = 0\n",
            "exec_output byte and entry limits must be greater than zero",
        });
    }
#endif

    for (const auto& item : cases) {
        const fs::path path = root / ("rejection-" + item.name + ".ini");
        write_text(path, item.contents);
        assert_config_rejected_with(path, item.error_fragment);
    }

    const auto relative_workdir = fs::name(root.filename().string() + "-relative-workdir");
    TEST_ASSERT(!fs::exists(relative_workdir));
    const fs::path relative_workdir_config = root / "relative-workdir.ini";
    write_text(
        relative_workdir_config,
        "target = builder-cpp\n"
        "listen_host = 127.0.0.1\n"
        "listen_port = 8181\n"
        "default_workdir = "
            + quote_config_value(relative_workdir.string()) + "\n"
    );
    assert_config_rejected_with(relative_workdir_config, "does not exist");
}

static void assert_default_config_values(const DaemonConfig& config) {
    TEST_ASSERT_EQ((config.max_open_sessions), (DEFAULT_MAX_OPEN_SESSIONS));
    TEST_ASSERT(config.allow_exec);
    TEST_ASSERT(config.allow_apply_patch);
    TEST_ASSERT(config.windows_posix_root.empty());
    TEST_ASSERT_EQ((config.stdin_write_timeout_ms), (DEFAULT_STDIN_WRITE_TIMEOUT_MS));
    TEST_ASSERT_EQ((config.request_timeout_ms), (DEFAULT_REQUEST_TIMEOUT_MS));
    TEST_ASSERT_EQ((config.blocking_workers), (DEFAULT_BLOCKING_WORKERS));
    TEST_ASSERT_EQ(
        (config.port_forward_limits.max_udp_binds),
        (DEFAULT_PORT_FORWARD_MAX_UDP_BINDS)
    );
    TEST_ASSERT_EQ(
        (config.port_forward_limits.max_active_tcp_streams),
        (DEFAULT_PORT_FORWARD_MAX_ACTIVE_TCP_STREAMS)
    );
    TEST_ASSERT_EQ(
        (config.port_forward_limits.max_tunnel_queued_bytes),
        (DEFAULT_PORT_FORWARD_MAX_TUNNEL_QUEUED_BYTES)
    );
    TEST_ASSERT_EQ(
        (config.port_forward_limits.connect_timeout_ms),
        (DEFAULT_PORT_FORWARD_CONNECT_TIMEOUT_MS)
    );
}

static void assert_bundled_example_loads(const fs::path& root, const fs::path& default_workdir) {
    fs::path example_path;
    if (fs::bundle_profile_enabled()) {
        example_path = fs::bundle_fixture("config/daemon-cpp.example.ini");
    } else {
        const fs::path fixtures =
            test_contract::contract_fixture_root().parent_path().parent_path();
        example_path = fixtures / "config" / "daemon-cpp.example.ini";
        if (!fs::exists(example_path)) {
            example_path = fixtures / "crates" / "remote-exec-daemon-cpp" / "config"
                           / "daemon-cpp.example.ini";
        }
    }
    std::string example = fs::read_file_bytes(example_path);
    const std::string::size_type workdir = example.find("\ndefault_workdir = ");
    TEST_ASSERT_NE((workdir), (std::string::npos));
    const std::string::size_type end = example.find('\n', workdir + 1U);
    example.replace(
        workdir + 1U,
        end - workdir - 1U,
        "default_workdir = " + quote_config_value(default_workdir.string())
    );
    const fs::path copy = root / "bundled-example.ini";
    write_text(copy, example);
    const DaemonConfig config = load_config(copy.string());
    TEST_ASSERT_EQ((config.connection_mode), (ConnectionMode::Listen));
    TEST_ASSERT_EQ((config.transport), (Transport::Http));
    TEST_ASSERT_EQ((config.default_workdir), (default_workdir.string()));
}

static void assert_output_config_validation(const fs::path& root, const fs::path& default_workdir) {
    const fs::path path = root / "output-limits.ini";
    const fs::path output = root / "transcripts";
    const fs::path replay = root / "replay";
    write_text(
        path,
        minimal_config_text(default_workdir)
            + "exec_replay_dir = " + quote_config_value(replay.string())
            + "\nexec_output_dir = " + quote_config_value(output.string())
            + "\nexec_output_per_session_bytes = 128\n"
              "exec_output_max_entries = 3\n"
              "exec_output_total_bytes = 384\n"
              "exec_output_ttl_seconds = 19\n"
              "experimental_apply_patch_target_encoding_autodetect = true\n"
    );
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    const DaemonConfig config = load_config(path.string());
    TEST_ASSERT_EQ((config.exec_replay.dir), (replay.string()));
    TEST_ASSERT_EQ((config.exec_output_dir), (output.string()));
    TEST_ASSERT_EQ((config.exec_output_per_session_bytes), (128UL));
    TEST_ASSERT_EQ((config.exec_output_max_entries), (3UL));
    TEST_ASSERT_EQ((config.exec_output_total_bytes), (384UL));
    TEST_ASSERT_EQ((config.exec_output_ttl_seconds), (19UL));
    TEST_ASSERT(config.experimental_apply_patch_target_encoding_autodetect);
#else
    assert_config_rejected_with(path, "TRANSCRIPT_SINK=on");
    TEST_ASSERT(!fs::exists(output));
#endif

    write_text(
        path,
        minimal_config_text(default_workdir)
            + "exec_replay_storage = memory\n"
              "exec_replay_window_bytes = 1024\n"
              "exec_replay_total_bytes = 65536\n"
    );
    const DaemonConfig memory_replay = load_config(path.string());
    TEST_ASSERT_EQ((memory_replay.exec_replay.storage), (ExecReplayStorage::Memory));
    TEST_ASSERT_EQ((memory_replay.exec_replay.window_bytes), (1024UL));
    TEST_ASSERT(memory_replay.exec_output_dir.empty());

    write_text(
        path,
        minimal_config_text(default_workdir)
            + "exec_replay_storage = memory\n"
              "exec_output_dir = "
            + quote_config_value(output.string()) + "\n"
    );
    TEST_ASSERT(config_rejected(path));

    const char* zero_keys[] = {
        "exec_output_per_session_bytes",
        "exec_output_max_entries",
        "exec_output_total_bytes",
    };
    for (const auto key : zero_keys) {
        write_text(
            path,
            minimal_config_text(default_workdir)
                + "exec_output_dir = " + quote_config_value(output.string()) + "\n" + key + " = 0\n"
        );
        TEST_ASSERT(config_rejected(path));
    }
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
    write_text(
        path,
        minimal_config_text(default_workdir) + "exec_output_dir = "
            + quote_config_value(output.string()) + "\nexec_output_ttl_seconds = 0\n"
    );
    TEST_ASSERT_EQ((load_config(path.string()).exec_output_ttl_seconds), (0UL));
    write_text(
        path,
        minimal_config_text(default_workdir)
            + "exec_output_dir = " + quote_config_value(output.string())
            + "\nexec_output_per_session_bytes = 129\n"
              "exec_output_max_entries = 3\n"
              "exec_output_total_bytes = 384\n"
    );
    const DaemonConfig independent_limits = load_config(path.string());
    TEST_ASSERT_EQ((independent_limits.exec_output_per_session_bytes), (129UL));
    TEST_ASSERT_EQ((independent_limits.exec_output_max_entries), (3UL));
    TEST_ASSERT_EQ((independent_limits.exec_output_total_bytes), (384UL));
#endif
    write_text(path, minimal_config_text(default_workdir) + "exec_replay_dir =\n");
    TEST_ASSERT(config_rejected(path));
}

static void assert_yield_operation_bounds(const fs::path& root, const fs::path& default_workdir) {
    const char* prefixes[] = {
        "yield_time_exec_command",
        "yield_time_write_stdin_poll",
        "yield_time_write_stdin_input",
    };
    const struct {
        unsigned long default_ms;
        unsigned long min_ms;
        unsigned long max_ms;
        bool valid;
    } cases[] = {
        {30UL, 20UL, 10UL, false},
        {9UL, 10UL, 20UL, false},
        {21UL, 10UL, 20UL, false},
        {10UL, 10UL, 20UL, true},
        {20UL, 10UL, 20UL, true},
    };
    const fs::path path = root / "yield-bounds.ini";
    for (const auto prefix : prefixes) {
        for (const auto& item : cases) {
            write_text(
                path,
                minimal_config_text(default_workdir) + prefix
                    + "_default_ms = " + std::to_string(item.default_ms) + "\n" + prefix
                    + "_min_ms = " + std::to_string(item.min_ms) + "\n" + prefix
                    + "_max_ms = " + std::to_string(item.max_ms) + "\n"
            );
            if (!item.valid) {
                TEST_ASSERT(config_rejected(path));
            } else {
                const DaemonConfig config = load_config(path.string());
                const YieldTimeOperationConfig* operation = &config.yield_time.exec_command;
                if (std::string(prefix) == "yield_time_write_stdin_poll")
                    operation = &config.yield_time.write_stdin_poll;
                else if (std::string(prefix) == "yield_time_write_stdin_input")
                    operation = &config.yield_time.write_stdin_input;
                TEST_ASSERT_EQ((operation->default_ms), (item.default_ms));
                TEST_ASSERT_EQ((operation->min_ms), (item.min_ms));
                TEST_ASSERT_EQ((operation->max_ms), (item.max_ms));
            }
        }
    }
}

#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) && defined(REMOTE_EXEC_CPP_HAS_POSIX_ICONV)
static void assert_filename_encoding_config(const fs::path& root, const fs::path& workdir) {
    const auto invalid = root / "encoding-invalid.ini";
    write_text(
        invalid,
        minimal_config_text(workdir) + "posix_filename_encoding = missing-codec-name\n"
    );
    assert_config_rejected_with(invalid, "posix_filename_encoding");
    bool gbk_supported = false;
    try {
        gbk_supported = path_encoding::resolve_codeset("GBK") == "GBK";
    } catch (const path_encoding::Error&) {
    }
    if (!gbk_supported)
        return;
    const auto probe_path = fs::path::physical(root.string() + "/\xD6\xD0");
    errno = 0;
    FILE* probe = fs::open_file(probe_path, "wb");
    if (probe == nullptr) {
        if (errno == EILSEQ || errno == EINVAL) {
            std::fprintf(
                stderr,
                "[ SKIPPED ] filename encoding config filesystem checks "
                "(filesystem rejects non-UTF-8 filenames)\n"
            );
            return;
        }
        TEST_FAIL_MESSAGE("unable to probe native non-UTF-8 filename support");
    }
    TEST_ASSERT_EQ((std::fclose(probe)), (0));
    TEST_ASSERT_EQ((std::remove(probe_path.c_str())), (0));
    const auto utf8 = root / "\xE4\xB8\xAD";
    const auto native = fs::path::physical(path_encoding::to_native_path(utf8.string(), "GBK"));
    path_utils::make_directory_if_missing(native.string());
    const auto path = root / "encoding-gbk.ini";
    write_text(path, minimal_config_text(utf8) + "posix_filename_encoding = GBK\n");
    const auto config = load_config(path.string());
    TEST_ASSERT_EQ((config.posix_filename_encoding), ("GBK"));
    TEST_ASSERT_EQ((config.default_workdir), (native.string()));
}
#endif

int main() {
    TEST_SUITE("config");
    const DaemonConfig default_config = DaemonConfig();
    TEST_ASSERT(default_config.daemon_id.empty());
    assert_default_config_values(default_config);
    TEST_ASSERT_EQ(
        (default_config.yield_time.exec_command.default_ms),
        (DEFAULT_YIELD_TIME_EXEC_COMMAND_DEFAULT_MS)
    );
    TEST_ASSERT_EQ(
        (default_config.yield_time.exec_command.max_ms),
        (DEFAULT_YIELD_TIME_EXEC_COMMAND_MAX_MS)
    );
    TEST_ASSERT_EQ(
        (default_config.yield_time.exec_command.min_ms),
        (DEFAULT_YIELD_TIME_EXEC_COMMAND_MIN_MS)
    );
    TEST_ASSERT_EQ(
        (default_config.yield_time.write_stdin_poll.default_ms),
        (DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_DEFAULT_MS)
    );
    TEST_ASSERT_EQ(
        (default_config.yield_time.write_stdin_poll.max_ms),
        (DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_MAX_MS)
    );
    TEST_ASSERT_EQ(
        (default_config.yield_time.write_stdin_poll.min_ms),
        (DEFAULT_YIELD_TIME_WRITE_STDIN_POLL_MIN_MS)
    );
    TEST_ASSERT_EQ(
        (default_config.yield_time.write_stdin_input.default_ms),
        (DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_DEFAULT_MS)
    );
    TEST_ASSERT_EQ(
        (default_config.yield_time.write_stdin_input.max_ms),
        (DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_MAX_MS)
    );
    TEST_ASSERT_EQ(
        (default_config.yield_time.write_stdin_input.min_ms),
        (DEFAULT_YIELD_TIME_WRITE_STDIN_INPUT_MIN_MS)
    );

    const fs::path root = fs::unique_test_root("remote-exec-cpp-config-test");
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path default_workdir = root / "work";
    const fs::path spaced_workdir = root / "work dir";
    fs::create_directories(default_workdir);
    fs::create_directories(spaced_workdir);

#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) && defined(REMOTE_EXEC_CPP_HAS_POSIX_ICONV)
    assert_filename_encoding_config(root, default_workdir);
#endif
    assert_identity_writeback_preserves_original_bytes(root, default_workdir);
    assert_bundled_example_loads(root, default_workdir);
    assert_output_config_validation(root, default_workdir);
    assert_yield_operation_bounds(root, default_workdir);

    const fs::path config_path = root / "daemon-cpp.ini";
    write_text(
        config_path,
        "# comment\n"
        "target = builder-cpp\n"
        "daemon_id = 00000000-0000-4000-8000-0000000000a1\n"
        "listen_host = 0.0.0.0\n"
        "listen_port = 8181\n"
        "default_workdir = "
            + quote_config_value(spaced_workdir.string())
            + "\n"
              "default_shell = /bin/sh\n"
              "windows_posix_root = "
            + quote_config_value(root.string())
            + "\n"
              "allow_login_shell = false\n"
              "allow_exec = false\n"
              "allow_apply_patch = false\n"
              "stdin_write_timeout_ms = 4321\n"
              "request_timeout_ms = 5432\n"
              "transfer_max_archive_bytes = 4096\n"
              "transfer_max_entry_bytes = 1024\n"
              "transfer_max_entries = 123\n"
              "transfer_max_path_bytes = 234\n"
              "max_open_sessions = 12\n"
              "port_forward_max_udp_binds = 15\n"
              "port_forward_max_active_tcp_streams = 19\n"
              "port_forward_max_tunnel_queued_bytes = 2097152\n"
              "port_forward_connect_timeout_ms = 8000\n"
              "yield_time_exec_command_default_ms = 15000\n"
              "yield_time_exec_command_max_ms = 60000\n"
              "yield_time_exec_command_min_ms = 500\n"
              "yield_time_write_stdin_poll_default_ms = 12000\n"
              "yield_time_write_stdin_input_max_ms = 45000\n"
    );

    const DaemonConfig config = load_config(config_path.string());
    TEST_ASSERT_EQ((config.target), ("builder-cpp"));
    TEST_ASSERT_EQ((config.daemon_id), ("00000000-0000-4000-8000-0000000000a1"));
    TEST_ASSERT_EQ((config.listen_host), ("0.0.0.0"));
    TEST_ASSERT_EQ((config.listen_port), (8181));

    const fs::path reverse_config_path = root / "daemon-cpp-reverse.ini";
    const std::string reverse_config_text =
        "target = builder-cpp\n"
        "connection_mode = reverse\n"
        "reverse_broker_host = broker.example.com\n"
        "reverse_broker_port = 9555\n"
        "reverse_broker_alternative_addresses = broker-vpn.example.com:9555;[2001:db8::20]:9555\n"
        "reverse_allow_insecure_http = true\n"
        "default_workdir = "
        + quote_config_value(default_workdir.string()) + "\n";
    write_text(reverse_config_path, reverse_config_text);
    const DaemonConfig reverse_config = load_config(reverse_config_path.string());
    TEST_ASSERT_EQ((reverse_config.connection_mode), (ConnectionMode::Reverse));
    TEST_ASSERT_EQ((reverse_config.reverse_route), ("builder-cpp"));
    TEST_ASSERT_EQ((reverse_config.reverse_broker_host), ("broker.example.com"));
    TEST_ASSERT_EQ((reverse_config.reverse_broker_port), (9555));
    TEST_ASSERT_EQ((reverse_config.reverse_connect_timeout_ms), (15000UL));
    TEST_ASSERT_EQ((reverse_config.reverse_registration_timeout_ms), (15000UL));
    TEST_ASSERT_EQ((reverse_config.reverse_broker_alternative_addresses.size()), (2U));
    TEST_ASSERT_EQ(
        (reverse_config.reverse_broker_alternative_addresses[0]),
        ("broker-vpn.example.com:9555")
    );
    TEST_ASSERT_EQ(
        (reverse_config.reverse_broker_alternative_addresses[1]),
        ("[2001:db8::20]:9555")
    );

    const fs::path reverse_timeouts_path = root / "reverse-timeouts.ini";
    write_text(
        reverse_timeouts_path,
        reverse_config_text
            + "reverse_connect_timeout_ms = 2345\n"
              "reverse_registration_timeout_ms = 6789\n"
    );
    const DaemonConfig reverse_timeouts = load_config(reverse_timeouts_path.string());
    TEST_ASSERT_EQ((reverse_timeouts.reverse_connect_timeout_ms), (2345UL));
    TEST_ASSERT_EQ((reverse_timeouts.reverse_registration_timeout_ms), (6789UL));
    write_text(reverse_timeouts_path, reverse_config_text + "reverse_route = build-linux\n");
    const auto routed = load_config(reverse_timeouts_path.string());
    TEST_ASSERT_EQ((routed.target), ("builder-cpp"));
    TEST_ASSERT_EQ((routed.reverse_route), ("build-linux"));
    write_text(reverse_timeouts_path, reverse_config_text + "reverse_route =\n");
    assert_config_rejected_with(reverse_timeouts_path, "reverse_route must not be empty");
    write_text(
        reverse_timeouts_path,
        reverse_config_text + "reverse_tls_server_name = localhost\n"
            + "reverse_tls_verify_server_name = true\n"
    );
    assert_config_rejected_with(reverse_timeouts_path, "require reverse_transport = tls");
    for (const std::string key :
         {"reverse_connect_timeout_ms", "reverse_registration_timeout_ms"}) {
        write_text(reverse_timeouts_path, reverse_config_text + key + " = 0\n");
        assert_config_rejected_with(reverse_timeouts_path, key + " must be greater than zero");
    }

    const fs::path tls_config_path = root / "daemon-cpp-tls.ini";
    write_text(
        tls_config_path,
        "target = builder-cpp\n"
        "listen_host = 0.0.0.0\n"
        "listen_port = 8181\n"
        "transport = tls\n"
        "tls_cert_pem = daemon.pem\n"
        "tls_key_pem = daemon.key\n"
        "tls_ca_pem = ca.pem\n"
        "tls_pinned_client_cert_pem = broker.pem\n"
        "tls_handshake_timeout_ms = 4321\n"
        "default_workdir = "
            + quote_config_value(default_workdir.string()) + "\n"
    );
    const DaemonConfig tls_config = load_config(tls_config_path.string());
    TEST_ASSERT_EQ((tls_config.transport), (Transport::Tls));
    TEST_ASSERT_EQ((tls_config.tls_cert_pem), ("daemon.pem"));
    TEST_ASSERT_EQ((tls_config.tls_pinned_client_cert_pem), ("broker.pem"));
    TEST_ASSERT_EQ((tls_config.tls_handshake_timeout_ms), (4321UL));
#ifdef REMOTE_EXEC_CPP_HAS_TLS
    const std::string fixture_tls =
        "target = display-name\n"
        "listen_host = 127.0.0.1\n"
        "listen_port = 8181\n"
        "transport = tls\n"
        "tls_cert_pem = "
        + quote_config_value(test_fs::bundle_fixture("tests/fixtures/tls/server.pem").string())
        + "\ntls_key_pem = "
        + quote_config_value(test_fs::bundle_fixture("tests/fixtures/tls/server.key").string())
        + "\ntls_ca_pem = "
        + quote_config_value(test_fs::bundle_fixture("tests/fixtures/tls/ca.pem").string())
        + "\ndefault_workdir = " + quote_config_value(default_workdir.string()) + "\n";
    write_text(tls_config_path, fixture_tls);
    const auto certificate_identity = load_config(tls_config_path.string());
    TEST_ASSERT_EQ((certificate_identity.daemon_id), ("00000000-0000-4000-8000-0000000000d1"));
    TEST_ASSERT_EQ(
        (load_config(tls_config_path.string()).daemon_id),
        (certificate_identity.daemon_id)
    );
    write_text(tls_config_path, fixture_tls + "daemon_id = 00000000-0000-4000-8000-0000000000d2\n");
    TEST_ASSERT_EQ(
        (load_config(tls_config_path.string()).daemon_id),
        ("00000000-0000-4000-8000-0000000000d2")
    );
#endif

    const fs::path reverse_tls_config_path = root / "daemon-cpp-reverse-tls.ini";
    write_text(
        reverse_tls_config_path,
        "target = builder-cpp\n"
        "connection_mode = reverse\n"
        "reverse_broker_host = broker.example.com\n"
        "reverse_broker_port = 9555\n"
        "reverse_transport = tls\n"
        "reverse_tls_cert_pem = daemon.pem\n"
        "reverse_tls_key_pem = daemon.key\n"
        "reverse_tls_ca_pem = ca.pem\n"
        "reverse_tls_server_name = broker.example.com\n"
        "reverse_tls_verify_server_name = true\n"
        "tls_handshake_timeout_ms = 5678\n"
        "default_workdir = "
            + quote_config_value(default_workdir.string()) + "\n"
    );
    const DaemonConfig reverse_tls_config = load_config(reverse_tls_config_path.string());
    TEST_ASSERT_EQ((reverse_tls_config.reverse_transport), (Transport::Tls));
    TEST_ASSERT_EQ((reverse_tls_config.reverse_tls_server_name), ("broker.example.com"));
    TEST_ASSERT_EQ((reverse_tls_config.tls_handshake_timeout_ms), (5678UL));
    const std::string ca_only_config = "target = visible-name\n"
                                       "connection_mode = reverse\n"
                                       "reverse_route = build-linux\n"
                                       "reverse_broker_host = broker.example.com\n"
                                       "reverse_broker_port = 9555\n"
                                       "reverse_transport = tls\n"
                                       "reverse_tls_cert_pem = daemon.pem\n"
                                       "reverse_tls_key_pem = daemon.key\n"
                                       "reverse_tls_ca_pem = ca.pem\n"
                                       "reverse_tls_pinned_server_cert_pem = broker.pem\n"
                                       "default_workdir = "
                                       + quote_config_value(default_workdir.string()) + "\n";
    write_text(reverse_timeouts_path, ca_only_config);
    const auto ca_only = load_config(reverse_timeouts_path.string());
    TEST_ASSERT(ca_only.reverse_tls_server_name.empty());
    TEST_ASSERT_EQ((ca_only.reverse_tls_pinned_server_cert_pem), ("broker.pem"));
    TEST_ASSERT_EQ((config.default_workdir), (spaced_workdir.string()));
    TEST_ASSERT_EQ((config.default_shell), ("/bin/sh"));
    TEST_ASSERT_EQ((config.windows_posix_root), (root.string()));
    TEST_ASSERT(!config.allow_login_shell);
    TEST_ASSERT(!config.allow_exec);
    TEST_ASSERT(!config.allow_apply_patch);
    TEST_ASSERT_EQ((config.stdin_write_timeout_ms), (4321UL));
    TEST_ASSERT_EQ((config.request_timeout_ms), (5432UL));
    TEST_ASSERT_EQ((config.transfer_limits.max_archive_bytes), (4096ULL));
    TEST_ASSERT_EQ((config.transfer_limits.max_entry_bytes), (1024ULL));
    TEST_ASSERT_EQ((config.transfer_limits.max_entries), (123ULL));
    TEST_ASSERT_EQ((config.transfer_limits.max_path_bytes), (234ULL));
    TEST_ASSERT_EQ((config.max_open_sessions), (12UL));
    TEST_ASSERT_EQ((config.port_forward_limits.max_udp_binds), (15UL));
    TEST_ASSERT_EQ((config.port_forward_limits.max_active_tcp_streams), (19UL));
    TEST_ASSERT_EQ((config.port_forward_limits.max_tunnel_queued_bytes), (2097152UL));
    TEST_ASSERT_EQ((config.port_forward_limits.connect_timeout_ms), (8000UL));
    TEST_ASSERT_EQ((config.yield_time.exec_command.default_ms), (15000UL));
    TEST_ASSERT_EQ((config.yield_time.exec_command.max_ms), (60000UL));
    TEST_ASSERT_EQ((config.yield_time.exec_command.min_ms), (500UL));
    TEST_ASSERT_EQ((config.yield_time.write_stdin_poll.default_ms), (12000UL));
    TEST_ASSERT_EQ((config.yield_time.write_stdin_poll.max_ms), (300000UL));
    TEST_ASSERT_EQ((config.yield_time.write_stdin_poll.min_ms), (5000UL));
    TEST_ASSERT_EQ((config.yield_time.write_stdin_input.default_ms), (250UL));
    TEST_ASSERT_EQ((config.yield_time.write_stdin_input.max_ms), (45000UL));
    TEST_ASSERT_EQ((config.yield_time.write_stdin_input.min_ms), (250UL));
    TEST_ASSERT(!config.sandbox_configured);

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    const fs::path synthetic_root = root / "synthetic-posix-root";
    const fs::path synthetic_workdir = synthetic_root / "work";
    fs::create_directories(synthetic_workdir);
    const fs::path synthetic_config_path = root / "synthetic-posix.ini";
    write_text(
        synthetic_config_path,
        minimal_config_text(fs::path("/work"))
            + "windows_posix_root = " + quote_config_value(synthetic_root.string()) + "\n"
    );
    const DaemonConfig synthetic_config = load_config(synthetic_config_path.string());
    TEST_ASSERT_EQ((synthetic_config.windows_posix_root), (synthetic_root.string()));
    TEST_ASSERT_EQ((synthetic_config.default_workdir), (synthetic_workdir.string()));
    std::string root_alias = synthetic_root.string();
    TEST_ASSERT(root_alias.size() > 2U && root_alias[1] == ':');
    root_alias.erase(1U, 1U);
    std::replace(root_alias.begin(), root_alias.end(), '\\', '/');
    for (const auto prefix : {"/", "/cygdrive/"}) {
        write_text(
            synthetic_config_path,
            minimal_config_text(fs::path("/work"))
                + "windows_posix_root = " + quote_config_value(prefix + root_alias) + "\n"
        );
        const auto config = load_config(synthetic_config_path.string());
        TEST_ASSERT_EQ((config.windows_posix_root), (synthetic_root.string()));
        TEST_ASSERT_EQ((config.default_workdir), (synthetic_workdir.string()));
    }

    const fs::path invalid_posix_root_config_path = root / "invalid-posix-root.ini";
    write_text(
        invalid_posix_root_config_path,
        minimal_config_text(default_workdir) + "windows_posix_root = relative\\root\n"
    );
    TEST_ASSERT(config_rejected(invalid_posix_root_config_path));
#endif

    const fs::path sandbox_workdir = root / "sandbox-work";
    const fs::path sandbox_tmp_workdir = root / "tmp-work";
    const fs::path sandbox_assets = root / "assets";
    fs::create_directories(sandbox_workdir);
    fs::create_directories(sandbox_tmp_workdir);
    fs::create_directories(sandbox_assets);
    const fs::path sandbox_config_path = root / "sandbox.ini";
    write_text(
        sandbox_config_path,
        "target = sandbox-cpp\n"
        "listen_host = 127.0.0.1\n"
        "listen_port = 8181\n"
        "default_workdir = "
            + quote_config_value(sandbox_workdir.string())
            + "\n"
              "sandbox_exec_cwd_allow = "
            + sandbox_workdir.string() + ";" + sandbox_tmp_workdir.string()
            + "\n"
              "sandbox_exec_cwd_deny = "
            + (sandbox_workdir / "private").string()
            + "\n"
              "sandbox_read_allow = "
            + sandbox_workdir.string() + ";" + sandbox_assets.string()
            + "\n"
              "sandbox_read_deny = "
            + (sandbox_workdir / ".git").string() + ";" + (sandbox_assets / "secrets").string()
            + "\n"
              "sandbox_write_allow = "
            + sandbox_workdir.string()
            + "\n"
              "sandbox_write_deny = "
            + (sandbox_workdir / ".git").string() + ";" + (sandbox_workdir / "readonly").string()
            + "\n"
    );
    const DaemonConfig sandbox_config = load_config(sandbox_config_path.string());
    assert_default_config_values(sandbox_config);
    TEST_ASSERT_EQ(
        (sandbox_config.transfer_limits.max_archive_bytes),
        (DEFAULT_TRANSFER_MAX_ARCHIVE_BYTES)
    );
    TEST_ASSERT_EQ(
        (sandbox_config.transfer_limits.max_entry_bytes),
        (DEFAULT_TRANSFER_MAX_ENTRY_BYTES)
    );
    TEST_ASSERT_EQ((sandbox_config.transfer_limits.max_entries), (DEFAULT_TRANSFER_MAX_ENTRIES));
    TEST_ASSERT_EQ(
        (sandbox_config.transfer_limits.max_path_bytes),
        (DEFAULT_TRANSFER_MAX_PATH_BYTES)
    );
    TEST_ASSERT(sandbox_config.sandbox_configured);
    TEST_ASSERT(sandbox_config.sandbox.exec_cwd.allow_present);
    TEST_ASSERT_EQ((sandbox_config.sandbox.exec_cwd.allow.size()), (2));
    TEST_ASSERT_EQ((sandbox_config.sandbox.exec_cwd.allow[0]), (sandbox_workdir.string()));
    TEST_ASSERT_EQ((sandbox_config.sandbox.exec_cwd.allow[1]), (sandbox_tmp_workdir.string()));
    TEST_ASSERT_EQ(
        (sandbox_config.sandbox.exec_cwd.deny[0]),
        ((sandbox_workdir / "private").string())
    );
    TEST_ASSERT(sandbox_config.sandbox.read.allow_present);
    TEST_ASSERT_EQ((sandbox_config.sandbox.read.allow[1]), (sandbox_assets.string()));
    TEST_ASSERT_EQ((sandbox_config.sandbox.read.deny[1]), ((sandbox_assets / "secrets").string()));
    TEST_ASSERT(sandbox_config.sandbox.write.allow_present);
    TEST_ASSERT_EQ((sandbox_config.sandbox.write.allow[0]), (sandbox_workdir.string()));
    TEST_ASSERT_EQ(
        (sandbox_config.sandbox.write.deny[1]),
        ((sandbox_workdir / "readonly").string())
    );

    const fs::path empty_allow_config_path = root / "sandbox-empty-allow.ini";
    write_text(
        empty_allow_config_path,
        minimal_config_text(default_workdir) + "sandbox_read_allow =\n"
    );
    const DaemonConfig empty_allow_config = load_config(empty_allow_config_path.string());
    TEST_ASSERT(empty_allow_config.sandbox.read.allow_present);
    TEST_ASSERT(empty_allow_config.sandbox.read.allow.empty());
    TEST_ASSERT(!empty_allow_config.sandbox.write.allow_present);

    assert_config_rejection_matrix(root, default_workdir);

    const fs::path empty_daemon_id_path = root / "empty-daemon-id.ini";
    write_text(empty_daemon_id_path, minimal_config_text(default_workdir) + "daemon_id =\n");
    const DaemonConfig generated_empty_id = load_config(empty_daemon_id_path.string());
    TEST_ASSERT(!generated_empty_id.daemon_id.empty());

    const fs::path missing_tls_path = root / "missing-tls-key.ini";
    write_text(
        missing_tls_path,
        minimal_config_text(default_workdir)
            + "transport = tls\n"
              "tls_cert_pem = daemon.pem\n"
              "tls_ca_pem = ca.pem\n"
    );
    assert_config_rejected_with(missing_tls_path, "missing required config key: tls_key_pem");

    const fs::path zero_tls_timeout_path = root / "zero-tls-timeout.ini";
    write_text(
        zero_tls_timeout_path,
        minimal_config_text(default_workdir)
            + "transport = tls\n"
              "tls_cert_pem = daemon.pem\n"
              "tls_key_pem = daemon.key\n"
              "tls_ca_pem = ca.pem\n"
              "tls_handshake_timeout_ms = 0\n"
    );
    assert_config_rejected_with(
        zero_tls_timeout_path,
        "tls_handshake_timeout_ms must be greater than zero"
    );

    const fs::path oversubscribed_replay_path = root / "oversubscribed-replay.ini";
    write_text(
        oversubscribed_replay_path,
        minimal_config_text(default_workdir)
            + "max_open_sessions = 2\n"
              "exec_replay_window_bytes = 1024\n"
              "exec_replay_total_bytes = 1024\n"
    );
    TEST_ASSERT(config_rejected(oversubscribed_replay_path));

    // Accept the largest whole number of windows that fits in an unsigned-long
    // budget, then reject one extra session. On 64-bit unsigned long the old
    // uint64_t product wrapped to zero for the rejected configuration.
    const unsigned long replay_total = std::numeric_limits<unsigned long>::max();
    const unsigned long replay_sessions = replay_total / 8UL;
    const fs::path replay_boundary_path = root / "replay-budget-boundary.ini";
    write_text(
        replay_boundary_path,
        minimal_config_text(default_workdir)
            + "max_open_sessions = " + std::to_string(replay_sessions)
            + "\nexec_replay_window_bytes = 8\nexec_replay_total_bytes = "
            + std::to_string(replay_total) + "\n"
    );
    const DaemonConfig replay_boundary = load_config(replay_boundary_path.string());
    TEST_ASSERT_EQ((replay_boundary.max_open_sessions), (replay_sessions));
    TEST_ASSERT_EQ((replay_boundary.exec_replay.total_bytes), (replay_total));

    const fs::path replay_overflow_path = root / "replay-budget-overflow.ini";
    write_text(
        replay_overflow_path,
        minimal_config_text(default_workdir)
            + "max_open_sessions = " + std::to_string(replay_sessions + 1UL)
            + "\nexec_replay_window_bytes = 8\nexec_replay_total_bytes = "
            + std::to_string(replay_total) + "\n"
    );
    TEST_ASSERT(config_rejected(replay_overflow_path));

    const fs::path large_limits_path = root / "large-limits.ini";
    const bool large_offsets = MAX_FILE_OFFSET > 3ULL * 1024U * 1024U * 1024U;
    write_text(
        large_limits_path,
        minimal_config_text(default_workdir)
            + "max_open_sessions = 1\n"
              "exec_replay_total_bytes = 5368709120\n"
              "max_transcript_bytes_per_broker = 5368709120\n"
              "exec_output_total_bytes = 5368709120\n"
              "exec_output_per_session_bytes = 5368709120\n"
            + (large_offsets ? "exec_replay_window_bytes = 3221225472\n" : "")
    );
    const DaemonConfig large_limits = load_config(large_limits_path.string());
    TEST_ASSERT_EQ((large_limits.exec_replay.total_bytes), (5368709120ULL));
    TEST_ASSERT_EQ((large_limits.max_transcript_bytes_per_broker), (5368709120ULL));
    TEST_ASSERT_EQ((large_limits.exec_output_total_bytes), (5368709120ULL));
    TEST_ASSERT_EQ((large_limits.exec_output_per_session_bytes), (5368709120ULL));
    if (large_offsets)
        TEST_ASSERT_EQ((large_limits.exec_replay.window_bytes), (3221225472ULL));

    {
        const fs::path generated_path = root / "generated-id.ini";
        write_text(generated_path, "# leading comment\n" + minimal_config_text(default_workdir));
        const DaemonConfig first = load_config(generated_path.string());
        TEST_ASSERT(!first.daemon_id.empty());
        const DaemonConfig second = load_config(generated_path.string());
        TEST_ASSERT_EQ((second.daemon_id), (first.daemon_id));
        std::ifstream generated_input(generated_path.string().c_str(), std::ios::binary);
        const std::string generated_text(
            (std::istreambuf_iterator<char>(generated_input)),
            std::istreambuf_iterator<char>()
        );
        TEST_ASSERT_NE((generated_text.find("# leading comment")), (std::string::npos));
        TEST_ASSERT_NE((generated_text.find("daemon_id = ")), (std::string::npos));
        if (test_fs::current_name_profile() != test_fs::name_profile::dos83) {
            TEST_ASSERT_NE((daemon_state_dir(first).find(first.daemon_id)), (std::string::npos));
        }

        const fs::path explicit_path = root / "explicit-id.ini";
        write_text(
            explicit_path,
            minimal_config_text(default_workdir)
                + "daemon_id = 00000000-0000-4000-8000-000000000001\n"
                  "state_dir = "
                + (root / "custom-state").string() + "\n"
        );
        const DaemonConfig explicit_config = load_config(explicit_path.string());
        TEST_ASSERT_EQ((explicit_config.daemon_id), ("00000000-0000-4000-8000-000000000001"));
        TEST_ASSERT_EQ((daemon_state_dir(explicit_config)), ((root / "custom-state").string()));

        const fs::path malformed_daemon_id_path = root / "malformed-daemon-id.ini";
        write_text(
            malformed_daemon_id_path,
            minimal_config_text(default_workdir) + "daemon_id = not-a-uuid\n"
        );
        TEST_ASSERT(config_rejected(malformed_daemon_id_path));

        const fs::path uppercase_daemon_id_path = root / "uppercase-daemon-id.ini";
        write_text(
            uppercase_daemon_id_path,
            minimal_config_text(default_workdir)
                + "daemon_id = 00000000-0000-4000-8000-00000000000A\n"
        );
        TEST_ASSERT(config_rejected(uppercase_daemon_id_path));

        StateLock first_lock(daemon_state_dir(explicit_config));
        bool locked = false;
        try {
            StateLock second_lock(daemon_state_dir(explicit_config));
        } catch (...) {
            locked = true;
        }
        TEST_ASSERT_EQ((locked), (file_locks_enabled()));

        const fs::path empty_allowlist_path = root / "empty-allowlist.ini";
        write_text(
            empty_allowlist_path,
            minimal_config_text(default_workdir) + "allowed_brokers =\n"
        );
        TEST_ASSERT(config_rejected(empty_allowlist_path));

        const fs::path bad_allowlist_path = root / "bad-allowlist.ini";
        write_text(
            bad_allowlist_path,
            minimal_config_text(default_workdir) + "allowed_brokers = not-a-uuid\n"
        );
        TEST_ASSERT(config_rejected(bad_allowlist_path));

        const fs::path uppercase_allowlist_path = root / "uppercase-allowlist.ini";
        write_text(
            uppercase_allowlist_path,
            minimal_config_text(default_workdir)
                + "allowed_brokers = 00000000-0000-4000-8000-00000000000A\n"
        );
        TEST_ASSERT(config_rejected(uppercase_allowlist_path));

        const fs::path multiple_allowlist_path = root / "multiple-allowlist.ini";
        write_text(
            multiple_allowlist_path,
            minimal_config_text(default_workdir)
                + "allowed_brokers = 00000000-0000-4000-8000-000000000001;"
                  "00000000-0000-4000-8000-000000000002\n"
        );
        const DaemonConfig multiple_allowlist = load_config(multiple_allowlist_path.string());
        TEST_ASSERT_EQ((multiple_allowlist.allowed_brokers.size()), (2U));

        const fs::path empty_expected_broker_path = root / "empty-expected-broker.ini";
        write_text(
            empty_expected_broker_path,
            minimal_config_text(default_workdir) + "expected_broker_id =\n"
        );
        TEST_ASSERT(config_rejected(empty_expected_broker_path));

        const fs::path bad_expected_broker_path = root / "bad-expected-broker.ini";
        write_text(
            bad_expected_broker_path,
            minimal_config_text(default_workdir) + "expected_broker_id = not-a-uuid\n"
        );
        TEST_ASSERT(config_rejected(bad_expected_broker_path));

        const fs::path nested_state_dir = root / "nested" / "state" / "dir";
        {
            StateLock nested_state_lock(nested_state_dir.string());
            TEST_ASSERT(test_fs::exists(nested_state_dir));
            TEST_ASSERT_EQ(
                (test_fs::exists(nested_state_dir / "state.lck")),
                (file_locks_enabled())
            );
        }
        {
            StateLock reacquired(nested_state_dir.string());
        }

#if defined(REMOTE_EXEC_CPP_PLATFORM_WIN32) && !defined(REMOTE_EXEC_CPP_NO_FILE_LOCKS)
        const auto config_lock_path = root / "config.lck";
        {
            FileLock config_lock(config_lock_path.string());
            TEST_ASSERT(!path_utils::remove_path(config_lock_path.string()));
            TEST_ASSERT(test_fs::exists(config_lock_path));
        }
        TEST_ASSERT(path_utils::remove_path(config_lock_path.string()));
#endif

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        if (geteuid() != 0) {
            const fs::path read_only_path = root / "read-only.ini";
            write_text(read_only_path, minimal_config_text(default_workdir));
            TEST_ASSERT_EQ((::chmod(read_only_path.string().c_str(), 0444)), (0));
            TEST_ASSERT(config_rejected(read_only_path));
            TEST_ASSERT_EQ((::chmod(read_only_path.string().c_str(), 0600)), (0));
        }

        const fs::path mode_path = root / "mode-preserved.ini";
        write_text(mode_path, minimal_config_text(default_workdir));
        test_fs::permissions(mode_path, test_fs::perms::owner_all, test_fs::perm_options::replace);
        (void)load_config(mode_path.string());
        const unsigned mode =
            static_cast<unsigned>(test_fs::status(mode_path).permissions()) & 0700U;
        TEST_ASSERT_EQ((mode), (0700U));
#endif
    }

    assert_shared_short_config_lock(root, default_workdir);
    return 0;
}
