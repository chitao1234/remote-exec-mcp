#include "core/exception_message.h"
#include <cstdio>
#include <exception>

#include "core/config.h"
#include "core/logging.h"
#include "platform/platform.h"
#include "runtime/server.h"

int main(int argc, char** argv) {
    platform::initialize_process_error_mode();
    init_logging();

    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <daemon-cpp.ini>\n", argv[0]);
        return 2;
    }

    try {
        const DaemonConfig config = load_config(argv[1]);
        REMOTE_EXEC_CPP_LOG(
            LOG_INFO,
            "main",
            "loaded daemon-cpp config for target `" + config.target + "`"
        );
        return run_server(config);
    } catch (...) {
        // log_message is suppressed when LOG_OFF is configured; keep the
        // fprintf so fatal startup errors always reach stderr regardless of
        // the configured log level.
        const auto cause = exception_message(std::current_exception());
        REMOTE_EXEC_CPP_LOG(LOG_ERROR, "main", cause);
        std::fprintf(stderr, "%s\n", cause.c_str());
        return 1;
    }
}
