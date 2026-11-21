#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

#include "core/logging.h"
#include "core/state_lock.h"
#include "core/state_paths.h"
#include "core/stdio_retry.h"
#include "platform/path_utils.h"
#include "platform/platform.h"
#include "platform/scoped_file.h"
#include "runtime/reactor_server.h"
#include "runtime/server.h"

#include "runtime/shutdown_wait.h"

static void write_test_bound_addr_file(const DaemonConfig& config, unsigned short bound_port) {
    if (config.test_bound_addr_file.empty()) {
        return;
    }
    ScopedFile out(path_utils::open_file(config.test_bound_addr_file, "wb"));
    if (!out.valid()) {
        throw std::runtime_error("failed to open test_bound_addr_file");
    }
    const std::string line = config.listen_host + ":" + std::to_string(bound_port) + "\n";
    if (!stdio_retry::fwrite_all(out.get(), line.data(), line.size()) || out.close() != 0) {
        throw std::runtime_error("failed to write test_bound_addr_file");
    }
}

int run_server(const DaemonConfig& config) {
    ShutdownWait shutdown;
    StateLock state_lock(daemon_state_dir(config));
    NetworkSession network;
    if (!shutdown.install_signal_handlers())
        throw std::runtime_error("failed to install shutdown signal handlers");

    ReactorServer server(config);
    std::string start_error;
    if (!server.start(&start_error)) {
        log_message(LOG_ERROR, "server", start_error);
        std::fprintf(stderr, "%s\n", start_error.c_str());
        return 1;
    }

    if (config.connection_mode == ConnectionMode::Listen) {
        write_test_bound_addr_file(config, server.bound_port());
    }

    LogMessageBuilder message(
        config.connection_mode == ConnectionMode::Reverse ? "connecting" : "listening"
    );
    const std::string log_host = config.connection_mode == ConnectionMode::Reverse
                                     ? config.reverse_broker_host
                                     : config.listen_host;
    const int log_port = config.connection_mode == ConnectionMode::Reverse
                             ? config.reverse_broker_port
                             : static_cast<int>(server.bound_port());
    message.raw("on")
        .raw(log_host)
        .field("port", log_port)
        .quoted_field("target", server.config().target)
        .quoted_field("platform", platform::platform_name())
        .quoted_field("arch", platform::arch_name())
        .quoted_field("default_shell", server.metadata().default_shell)
        .quoted_field("daemon_instance_id", server.metadata().daemon_instance_id);
    log_message(LOG_INFO, "server", message.str());

    std::thread shutdown_thread([&server, &shutdown]() {
        shutdown.wait();
        server.request_stop();
    });

    try {
        server.run();
    } catch (...) {
        shutdown.wake();
        shutdown_thread.join();
        throw;
    }
    shutdown.wake();
    shutdown_thread.join();

    log_message(LOG_INFO, "server", "shutdown complete");
    return 0;
}
