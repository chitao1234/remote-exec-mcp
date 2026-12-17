#pragma once

#include <csignal>
#include <cstdio>
#include <sys/wait.h>

#include "platform/posix_fd.h"

// The normal test binary doubles as a fixture so this regression does not
// depend on Python or an external setsid utility. A readiness pipe makes the
// leader exit only after its child has escaped while retaining stdout.
bool run_exec_escape_fixture(int argc, char** argv) {
    if (argc != 3 || std::string(argv[1]) != "--exec-escape-writer")
        return false;
    int ready[2];
    TEST_ASSERT_EQ((::pipe(ready)), (0));
    const auto child = ::fork();
    TEST_ASSERT(child >= 0);
    if (!child) {
        ::close(ready[0]);
        ::alarm(30U); // Guaranteed bound even if a parent test assertion aborts.
        if (::setsid() < 0)
            _exit(2);
        {
            std::ofstream pid(argv[2]);
            pid << ::getpid();
            pid.flush();
            if (!pid)
                _exit(3);
        }
        const char byte = 'r';
        if (posix_fd::write_retry(ready[1], &byte, 1U) != 1)
            _exit(4);
        ::close(ready[1]);
        for (;;)
            ::pause();
    }
    ::close(ready[1]);
    char byte;
    TEST_ASSERT_EQ((posix_fd::read_retry(ready[0], &byte, 1U)), (1));
    ::close(ready[0]);
    const char marker[] = "leader-end\n";
    TEST_ASSERT_EQ(
        (posix_fd::write_retry(STDOUT_FILENO, marker, sizeof(marker) - 1U)),
        (sizeof(marker) - 1U)
    );
    return true;
}

class EscapedExecWriter {
public:
    explicit EscapedExecWriter(const test_fs::path& path) : path_(path) {}
    ~EscapedExecWriter() {
        if (test_fs::exists(path_)) {
            const auto pid = read_pid();
            if (pid > 1) {
                ::kill(pid, SIGKILL);
                // The service's reaper may have adopted the orphan on Linux;
                // collect it when this platform makes it our child.
                int ignored;
                (void)::waitpid(pid, &ignored, WNOHANG);
            }
        }
    }
    pid_t read_pid() const {
        return static_cast<pid_t>(std::strtol(read_text_file(path_).c_str(), nullptr, 10));
    }
    const test_fs::path& path() const { return path_; }

private:
    test_fs::path path_;
};

void test_exec_abandon_lifecycle(const char* test_binary) {
    char* const absolute = ::realpath(test_binary, nullptr);
    TEST_ASSERT_NE((absolute), (nullptr));
    const std::string binary(absolute);
    std::free(absolute);
    const auto root = test_fs::unique_test_root("cpp-exec-escape-abandon");
    test_fs::create_directories(root);
    DaemonConfig config;
    config.target = "escape-test";
    config.default_workdir = root.string();
    config.exec_replay.dir = (root / "replay").string();
    AppMetadata metadata;
    metadata.default_shell = "/bin/sh";
    metadata.capabilities = DaemonCapabilities();
    AppSandboxState sandbox;
    PathResolutionContext paths(
        config.default_workdir,
        config.windows_posix_root,
        sandbox.active()
    );
    ExecRequestContext context(paths, metadata.capabilities, metadata.default_shell, false);
    EventLoop loop;
    BlockingPool pool(1U, 8U);
    ExecService exec(
        context,
        config.target,
        "instance",
        1000U,
        1U,
        true,
        &loop,
        &pool,
        config.exec_replay,
        "escape-daemon"
    );
    std::thread owner([&]() { loop.run(); });
    auto broker = std::make_shared<MuxBrokerOwner>("owner");
    const auto start = [&](const std::string& command) {
        const auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto result = done->get_future();
        remote_exec::wire::ExecStartRequest request;
        request.cmd = command;
        request.tty = false;
        exec.start_async(
            remote_exec::wire::ExecOpen::start(std::move(request)),
            test_mux_peer::connection_lease(broker),
            [done](const ExecRpcOutcome& outcome) { done->set_value(outcome); }
        );
        TEST_ASSERT_EQ((result.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        const auto outcome = result.get();
        TEST_ASSERT(!outcome.has_error);
        TEST_ASSERT(exec.adopt_session(
            outcome.response.daemon_session_id,
            test_mux_peer::connection_lease(broker)
        ));
        return outcome.response.daemon_session_id;
    };
    for (unsigned scenario = 0U; scenario < 3U; ++scenario) {
        EscapedExecWriter escaped(root / ("escaped-" + std::to_string(scenario)));
        const auto command = "exec " + test_commands::quote_shell_path(test_fs::path(binary))
                             + " --exec-escape-writer "
                             + test_commands::quote_shell_path(escaped.path());
        const auto id = start(command);
        const auto output = exec.find_output(id);
        TEST_ASSERT(output);
        const auto deadline = platform::monotonic_ms() + 3000U;
        const std::string marker = "leader-end\n";
        while ((output->total_bytes() < marker.size() || !exec.process_exited_for_testing(id))
               && !output->terminal_published() && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1U);
        const auto state = output->snapshot();
        const auto bytes = output->read(0U, 1024U).bytes;
        const bool leader_exited = exec.process_exited_for_testing(id);
        if (bytes != marker || !leader_exited || state.terminal) {
            std::string detail = "scenario=" + std::to_string(scenario)
                                 + " pid_file=" + std::to_string(test_fs::exists(escaped.path()))
                                 + " leader_exited=" + std::to_string(leader_exited)
                                 + " replay_bytes=" + std::to_string(state.total_bytes)
                                 + " replay_prefix=" + bytes;
            if (state.terminal) {
                if (const auto exited = state.terminal->outcome.as_exited()) {
                    if (const auto code = exited->as_code())
                        detail += " exit_code=" + std::to_string(*code);
                    else if (const auto signal = exited->as_signal())
                        detail += " exit_signal=" + std::to_string(*signal);
                } else if (const auto failure = state.terminal->outcome.as_capture_failed()) {
                    detail += " capture_error=" + failure->error.code;
                    if (failure->error.operation.has)
                        detail += " operation=" + failure->error.operation.value;
                }
            }
            TEST_FAIL_MESSAGE(detail);
        }
        TEST_ASSERT(test_fs::exists(escaped.path()));
        const auto child = escaped.read_pid();
        TEST_ASSERT(child > 1 && ::kill(child, 0) == 0);
        const auto replay_path = test_fs::path(output->path());
        TEST_ASSERT(test_fs::exists(replay_path));
        const auto released = std::make_shared<std::promise<void>>();
        auto release = released->get_future();
        if (scenario == 0U) {
            exec.release_async(
                id,
                test_mux_peer::connection_lease(broker),
                remote_exec::wire::ExecReleaseMode::abandon(
                    remote_exec::wire::ExecCloseCause::Abandoned
                ),
                [released](const ExecRpcOutcome& result) {
                    TEST_ASSERT(!result.has_error);
                    released->set_value();
                }
            );
        } else if (scenario == 1U) {
            broker->expire();
            exec.evict_owner_async(broker, [released]() { released->set_value(); });
        } else {
            // Production performs final synchronous shutdown after its loop
            // threads stop. It must join output workers without requiring EOF.
            on_loop(loop, [&]() { loop.stop(); });
            owner.join();
            std::thread shutdown([&]() {
                exec.cancel_all();
                released->set_value();
            });
            TEST_ASSERT_EQ(
                (release.wait_for(std::chrono::seconds(3))),
                (std::future_status::ready)
            );
            shutdown.join();
        }
        TEST_ASSERT_EQ((release.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
        TEST_ASSERT(!exec.find_output(id));
        TEST_ASSERT(output->discarded() && !output->terminal());
        if (scenario < 2U)
            TEST_ASSERT(!test_fs::exists(replay_path));
        TEST_ASSERT_EQ((::kill(child, 0)), (0)); // Actual recovery did not wait for the escape.
        if (scenario == 1U)
            broker = std::make_shared<MuxBrokerOwner>("owner");
        if (scenario < 2U) {
            const auto next = start("printf next");
            const auto complete = exec.find_output(next);
            const auto deadline = platform::monotonic_ms() + 3000U;
            while (!complete->terminal() && platform::monotonic_ms() < deadline)
                platform::sleep_ms(1U);
            TEST_ASSERT(complete->terminal());
            const auto cleanup = std::make_shared<std::promise<void>>();
            auto cleaned = cleanup->get_future();
            exec.release_async(
                next,
                test_mux_peer::connection_lease(broker),
                remote_exec::wire::ExecReleaseMode::committed(4U),
                [cleanup](const ExecRpcOutcome& result) {
                    TEST_ASSERT(!result.has_error);
                    cleanup->set_value();
                }
            );
            TEST_ASSERT_EQ(
                (cleaned.wait_for(std::chrono::seconds(3))),
                (std::future_status::ready)
            );
        }
    }
    pool.stop();
    test_fs::remove_all(root);
}
