#pragma once
#include "platform/platform_macro.h"

#include "test_commands.h"
#include "test_mux_peer.h"

namespace test_exec_capacity {

enum class Victim { First, Second };

inline void assert_victim(
    bool first_finished,
    bool second_finished,
    bool touch_first,
    Victim expected
) {
    using namespace test_mux_peer;
    const auto root = test_fs::unique_test_root("cpp-exec-capacity-victim");
    test_fs::create_directories(root);
    {
        DaemonConfig config;
        config.target = "capacity-victim";
        config.default_workdir = root.string();
        config.exec_replay.storage = ExecReplayStorage::Memory;
        AppMetadata metadata;
        metadata.default_shell = platform::resolve_default_shell("");
        metadata.capabilities = detect_daemon_capabilities(config);
        PathResolutionContext paths(config.default_workdir, config.windows_posix_root, nullptr);
        ExecRequestContext context(paths, metadata.capabilities, metadata.default_shell, false);
        EventLoop loop;
        BlockingPool pool(1U, 8U);
        ExecService exec(
            context,
            config.target,
            "instance",
            1000U,
            2U,
            true,
            &loop,
            &pool,
            config.exec_replay,
            "capacity-daemon",
            2U
        );
        std::thread owner([&]() { loop.run(); });
        const auto broker = std::make_shared<MuxBrokerOwner>("owner");
        const auto lease = connection_lease(broker);
        const auto start = [&](bool finished) {
            remote_exec::wire::ExecStartRequest request;
            if (finished)
                request.cmd = "echo capacity-finished";
            else
                request = test_commands::delay_request(120000U);
            auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
            auto ready = done->get_future();
            exec.start_async(
                remote_exec::wire::ExecOpen::start(std::move(request)),
                lease,
                [done](const ExecRpcOutcome& value) { done->set_value(value); }
            );
            TEST_ASSERT_FUTURE_READY(ready, std::chrono::seconds(10));
            const auto result = ready.get();
            TEST_ASSERT(!result.has_error);
            const auto id = result.response.daemon_session_id;
            TEST_ASSERT(exec.adopt_session(id, lease));
            const auto output = exec.find_output(id);
            TEST_ASSERT(output);
            if (finished) {
                const auto deadline = platform::monotonic_ms() + test_assert::timeout_ms(10000U);
                while (!output->terminal() && platform::monotonic_ms() < deadline)
                    platform::sleep_ms(10U);
            }
            TEST_ASSERT_EQ((bool(output->terminal())), (finished));
            return id;
        };
        const auto first = start(first_finished);
        const auto second = start(second_finished);
        const auto first_output = exec.find_output(first);
        const auto second_output = exec.find_output(second);
        if (touch_first) {
            // A completed poll moves the first source after the second in the
            // service's touch order, independent of timer resolution or sleeps.
            ExecInputRequest poll;
            poll.daemon_session_id = first;
            auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
            auto ready = done->get_future();
            write_exec_service(exec, poll, lease, [done](const ExecRpcOutcome& result) {
                done->set_value(result);
            });
            TEST_ASSERT_FUTURE_READY(ready, std::chrono::seconds(10));
            TEST_ASSERT(!ready.get().has_error);
        }

        const auto replacement = start(true);
        const auto& victim = expected == Victim::First ? first : second;
        const auto& victim_output = expected == Victim::First ? first_output : second_output;
        const auto& survivor = expected == Victim::First ? second : first;
        const auto& survivor_output = expected == Victim::First ? second_output : first_output;
        TEST_ASSERT(!exec.find_output(victim));
        TEST_ASSERT(victim_output->discarded());
        TEST_ASSERT(exec.find_output(survivor) == survivor_output);
        TEST_ASSERT_EQ(
            (bool(survivor_output->terminal())),
            (expected == Victim::First ? second_finished : first_finished)
        );

        for (const auto& id : {survivor, replacement}) {
            auto done = std::make_shared<std::promise<void>>();
            auto ready = done->get_future();
            exec.abandon_async(id, [done]() { done->set_value(); });
            TEST_ASSERT_FUTURE_READY(ready, std::chrono::seconds(10));
            TEST_ASSERT(!exec.find_output(id));
        }
        on_loop(loop, [&]() { loop.stop(); });
        owner.join();
        exec.cancel_all();
        pool.stop();
    }
    test_fs::remove_all(root);
}

inline void test_terminal_precedes_older_running() {
    assert_victim(false, true, false, Victim::Second);
}

inline void test_running_uses_last_touch() {
    assert_victim(false, false, false, Victim::First);
    assert_victim(false, false, true, Victim::Second);
}

inline void test_terminal_uses_last_touch() {
    assert_victim(true, true, false, Victim::First);
    assert_victim(true, true, true, Victim::Second);
}

inline void run() {
    TEST_RUN(test_terminal_precedes_older_running());
    TEST_RUN(test_running_uses_last_touch());
    TEST_RUN(test_terminal_uses_last_touch());
}

} // namespace test_exec_capacity
