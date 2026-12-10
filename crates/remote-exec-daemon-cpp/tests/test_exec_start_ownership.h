#pragma once
#include "platform/platform_macro.h"

#include <atomic>

#include "rpc/exec_request_utils.h"
#include "test_commands.h"
#include "test_mux_peer.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <cerrno>
#include <csignal>
#include <unistd.h>

inline pid_t read_spawned_pid(const test_fs::path& file) {
    const auto deadline = platform::monotonic_ms() + 3000U;
    while (platform::monotonic_ms() < deadline) {
        if (test_fs::exists(file)) {
            const auto text = test_fs::read_file_bytes(file);
            if (!text.empty() && text.back() == '\n') {
                const auto pid = static_cast<pid_t>(std::stol(text));
                TEST_ASSERT(pid > 0 && ::kill(pid, 0) == 0);
                return pid;
            }
        }
        platform::sleep_ms(1U);
    }
    TEST_FAIL_MESSAGE("spawned process did not publish its PID");
    return -1;
}
#endif

inline void test_exec_shutdown_discards_unadopted_start() {
    using namespace test_mux_peer;
    const auto root = test_fs::unique_test_root("cpp-exec-unadopted-shutdown");
    test_fs::create_directories(root);
    {
        DaemonConfig config;
        config.target = "shutdown-start";
        config.default_workdir = root.string();
        config.exec_replay.dir = (root / "replay").string();
        AppMetadata metadata;
        metadata.default_shell = platform::resolve_default_shell("");
        metadata.capabilities = detect_daemon_capabilities(config);
        PathResolutionContext paths(config.default_workdir, config.windows_posix_root, nullptr);
        ExecRequestContext context(paths, metadata.capabilities, metadata.default_shell, false);
        std::unique_ptr<EventLoop> loop(new EventLoop());
        BlockingPool pool(1U, 8U);
        ExecService exec(
            context,
            config.target,
            "instance",
            1000U,
            1U,
            true,
            loop.get(),
            &pool,
            config.exec_replay,
            "shutdown-daemon",
            1U
        );
        std::promise<void> spawned, release;
        auto spawn_ready = spawned.get_future();
        const auto released = release.get_future().share();
        std::shared_ptr<ExecReplayLog> output;
        exec.spawned_for_testing = [&](const std::shared_ptr<ExecReplayLog>& value) {
            output = value;
            spawned.set_value();
            released.wait();
        };
        std::thread owner([&]() { loop->run(); });
        const auto broker = std::make_shared<MuxBrokerOwner>("owner");
        remote_exec::wire::ExecStartRequest request;
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        request.cmd =
            "printf '%s\\n' $$ > " + test_fs::name_string("child.pid") + "; exec sleep 30";
#elif defined(REMOTE_EXEC_CPP_PLATFORM_WIN32)
        request = test_commands::delay_request(30000U);
#endif
        bool delivered = false;
        exec.start_async(
            remote_exec::wire::ExecOpen::start(std::move(request)),
            test_mux_peer::connection_lease(broker),
            [&](const ExecRpcOutcome&) { delivered = true; }
        );
        TEST_ASSERT_EQ(
            (spawn_ready.wait_for(std::chrono::seconds(3))),
            (std::future_status::ready)
        );
        TEST_ASSERT(output && test_fs::exists(test_fs::path(output->path())));
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        const auto pid = read_spawned_pid(root / "child.pid");
#endif
        on_loop(*loop, [&]() { loop->stop(); });
        owner.join();
        exec.cancel_all(); // The child has not reached the source registry.
        release.set_value();
        pool.stop(); // Drains spawn, which posts adoption to the stopped loop.
        TEST_ASSERT(test_fs::exists(test_fs::path(output->path())));
        loop.reset(); // Discarding that handoff must release its physical source.
        TEST_ASSERT(!delivered);
        TEST_ASSERT(!test_fs::exists(test_fs::path(output->path())));
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        TEST_ASSERT(::kill(pid, 0) == -1 && errno == ESRCH);
#endif
    }
    test_fs::remove_all(root);
}

inline void test_invalid_exec_workdir_is_classified_before_spawn() {
    const auto root = test_fs::unique_test_root("cpp-invalid-exec-workdir");
    test_fs::create_directories(root);
    const auto file = root / "file";
    test_fs::write_file_bytes(file, "not a directory");

    const auto expect_error = [](const std::string& path, const char* reason) {
        bool rejected = false;
        try {
            validate_exec_workdir(path);
        } catch (const ExecRequestFailure& error) {
            rejected = true;
            TEST_ASSERT_EQ((error.code), (remote_exec::contract::RpcErrorCode::InvalidWorkdir));
            TEST_ASSERT_EQ((error.reason), (reason));
            TEST_ASSERT_EQ((error.workdir), (path));
        }
        TEST_ASSERT(rejected);
    };

    expect_error((root / "missing").string(), "not_found");
    expect_error(file.string(), "not_directory");
    test_fs::remove_all(root);
}

inline void test_exec_start_payload_ownership() {
    test_invalid_exec_workdir_is_classified_before_spawn();
    test_exec_shutdown_discards_unadopted_start();
    using namespace test_mux_peer;
    const auto root = test_fs::unique_test_root("cpp-exec-start-ownership");
    test_fs::create_directories(root);
    {
        DaemonConfig config;
        config.target = "start-ownership";
        config.default_workdir = root.string();
        config.exec_replay.dir = (root / "replay").string();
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
            1U,
            true,
            &loop,
            &pool,
            config.exec_replay,
            "ownership-daemon",
            1U
        );
        std::thread owner([&]() { loop.run(); });
        const auto broker = std::make_shared<MuxBrokerOwner>("owner");
        const auto outcome = [](std::future<ExecRpcOutcome>& ready) {
            TEST_ASSERT_EQ((ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
            return ready.get();
        };
        const auto start = [&](remote_exec::wire::ExecStartRequest request) {
            const auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
            auto ready = done->get_future();
            exec.start_async(
                remote_exec::wire::ExecOpen::start(std::move(request)),
                test_mux_peer::connection_lease(broker),
                [done](const ExecRpcOutcome& value) { done->set_value(value); }
            );
            return outcome(ready);
        };
        {
            PoolGate blocked(pool, 1U);
            remote_exec::wire::ExecStartRequest request;
            request.cmd = "echo cancelled > " + test_fs::name_string("queued-started.txt");
            auto open = remote_exec::wire::ExecOpen::start(std::move(request));
            const auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
            auto ready = done->get_future();
            const auto interest = exec.start_async(
                std::move(open),
                test_mux_peer::connection_lease(broker),
                [done](const ExecRpcOutcome& value) { done->set_value(value); }
            );
            TEST_ASSERT(!open.as_start()); // Queue owns the sole wire payload.
            on_loop(loop, [&]() { interest->cancel(); });
            blocked.release();
            const auto result = outcome(ready);
            TEST_ASSERT(
                result.has_error
                && result.error.code == remote_exec::contract::RpcErrorCode::RequestTimeout
            );
            drain_pool_work(pool, loop);
            TEST_ASSERT(!test_fs::exists(root / "queued-started.txt"));
        }

        {
            std::promise<std::shared_ptr<ExecReplayLog>> spawned;
            auto spawn_ready = spawned.get_future();
            std::promise<void> release;
            const auto released = release.get_future().share();
            on_loop(loop, [&]() {
                exec.spawned_for_testing = [&](const std::shared_ptr<ExecReplayLog>& output) {
                    spawned.set_value(output);
                    released.wait();
                };
            });
            remote_exec::wire::ExecStartRequest request;
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
            request.cmd =
                "printf '%s\\n' $$ > " + test_fs::name_string("cancel.pid") + "; exec sleep 30";
#elif defined(REMOTE_EXEC_CPP_PLATFORM_WIN32)
            request.cmd = test_commands::delay_command(30000U);
#endif
            const auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
            auto ready = done->get_future();
            const auto interest = exec.start_async(
                remote_exec::wire::ExecOpen::start(std::move(request)),
                test_mux_peer::connection_lease(broker),
                [done](const ExecRpcOutcome& value) { done->set_value(value); }
            );
            TEST_ASSERT_EQ(
                (spawn_ready.wait_for(std::chrono::seconds(3))),
                (std::future_status::ready)
            );
            const auto output = spawn_ready.get();
            const auto replay = test_fs::path(output->path());
            TEST_ASSERT(test_fs::exists(replay));
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
            const auto pid = read_spawned_pid(root / "cancel.pid");
#endif
            // The spawn worker is held after creating the process and before
            // posting its handoff. The event loop can still cancel the request.
            on_loop(loop, [&]() { interest->cancel(); });
            TEST_ASSERT_EQ(
                (ready.wait_for(std::chrono::milliseconds(0))),
                (std::future_status::timeout)
            );
            release.set_value();
            const auto cancelled = outcome(ready);
            TEST_ASSERT(
                cancelled.has_error
                && cancelled.error.code == remote_exec::contract::RpcErrorCode::RequestTimeout
            );
            TEST_ASSERT(cancelled.response.daemon_session_id.empty());
            on_loop(loop, [&]() { exec.spawned_for_testing = {}; });
            const auto deadline = platform::monotonic_ms() + 5000U;
            while (test_fs::exists(replay) && platform::monotonic_ms() < deadline)
                platform::sleep_ms(1U);
            TEST_ASSERT(output->discarded() && !test_fs::exists(replay));
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
            TEST_ASSERT(::kill(pid, 0) == -1 && errno == ESRCH);
#endif
        }

        // Reuse the sole session slot after the cancelled spawn is retired.
        std::atomic<std::size_t> start_workers(0U);
        exec.start_worker_for_testing = [&]() { start_workers.fetch_add(1U); };
        remote_exec::wire::ExecStartRequest request;
        request.cmd = "invalid-fast-start";
        request.login.has = true;
        request.login.value = true;
        const auto invalid_fast = start(std::move(request));
        TEST_ASSERT(
            invalid_fast.has_error
            && invalid_fast.error.code == remote_exec::contract::RpcErrorCode::LoginShellDisabled
        );
        TEST_ASSERT_EQ((start_workers.load()), (1U));
        start_workers.store(0U);

        request = test_commands::delay_request(30000U);
        const auto first = start(std::move(request));
        TEST_ASSERT_EQ((start_workers.load()), (1U));
        TEST_ASSERT(!first.has_error);
        const auto id = first.response.daemon_session_id;
        TEST_ASSERT(exec.adopt_session(id, test_mux_peer::connection_lease(broker)));
        const auto source = exec.find_output(id);
        TEST_ASSERT(source && !source->terminal());

        // Validate before selecting any capacity victim. A large rejected
        // command must neither spawn nor evict the running source.
        request = remote_exec::wire::ExecStartRequest();
        request.cmd.assign(1024U * 1024U, 'x');
        request.login.has = true;
        request.login.value = true;
        const auto invalid = start(std::move(request));
        TEST_ASSERT(
            invalid.has_error
            && invalid.error.code == remote_exec::contract::RpcErrorCode::LoginShellDisabled
        );
        TEST_ASSERT(exec.find_output(id) == source && !source->terminal());

        // A real subscriber keeps the victim in its source registry until an
        // explicit release, making the subsequent capacity wait deterministic.
        const auto subscription = source->subscribe([]() {});
        const auto wait_prepared = [&](const std::shared_ptr<ExecRequestInterest>& interest) {
            std::weak_ptr<const ExecStartRequestSpec> prepared;
            const auto deadline = platform::monotonic_ms() + 3000U;
            while (prepared.expired() && platform::monotonic_ms() < deadline) {
                on_loop(loop, [&]() {
                    std::size_t wire_bytes = 0U;
                    prepared = exec.waiting_start_for_testing(interest, &wire_bytes);
                    if (!prepared.expired())
                        TEST_ASSERT_EQ((wire_bytes), (0U));
                });
                if (prepared.expired())
                    platform::sleep_ms(1U);
            }
            TEST_ASSERT(!prepared.expired());
            return prepared;
        };
        {
            request = remote_exec::wire::ExecStartRequest();
            request.cmd.assign(1024U * 1024U, 'x');
            const auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
            auto ready = done->get_future();
            const auto interest = exec.start_async(
                remote_exec::wire::ExecOpen::start(std::move(request)),
                test_mux_peer::connection_lease(broker),
                [done](const ExecRpcOutcome& value) { done->set_value(value); }
            );
            const auto prepared = wait_prepared(interest);
            TEST_ASSERT_EQ((prepared.lock()->cmd.size()), (1024U * 1024U));
            TEST_ASSERT_EQ(
                (ready.wait_for(std::chrono::milliseconds(0))),
                (std::future_status::timeout)
            );
            interest->cancel();
            const auto result = outcome(ready);
            TEST_ASSERT(
                result.has_error
                && result.error.code == remote_exec::contract::RpcErrorCode::RequestTimeout
            );
            // The preparation worker may still be returning after its handoff
            // ran on the loop. Fence both owners before checking reclamation.
            drain_pool_work(pool, loop);
            TEST_ASSERT(prepared.expired());
        }

        request = remote_exec::wire::ExecStartRequest();
        request.cmd = "echo spawn-owned-once";
        start_workers.store(0U);
        const auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto ready = done->get_future();
        const auto interest = exec.start_async(
            remote_exec::wire::ExecOpen::start(std::move(request)),
            test_mux_peer::connection_lease(broker),
            [done](const ExecRpcOutcome& value) { done->set_value(value); }
        );
        const auto prepared = wait_prepared(interest);
        TEST_ASSERT_EQ((start_workers.load()), (1U));
        source->unsubscribe(subscription);
        const auto released = std::make_shared<std::promise<void>>();
        auto release_ready = released->get_future();
        exec.abandon_async(id, [released]() { released->set_value(); });
        TEST_ASSERT_EQ(
            (release_ready.wait_for(std::chrono::seconds(3))),
            (std::future_status::ready)
        );
        const auto spawned = outcome(ready);
        TEST_ASSERT_EQ((start_workers.load()), (2U));
        TEST_ASSERT(!spawned.has_error);
        TEST_ASSERT(prepared.expired());
        const auto spawned_id = spawned.response.daemon_session_id;
        TEST_ASSERT(exec.adopt_session(spawned_id, test_mux_peer::connection_lease(broker)));
        const auto output = exec.find_output(spawned_id);
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (!output->terminal() && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1U);
        TEST_ASSERT(output->terminal());
        TEST_ASSERT_NE(
            (output->read(0U, 1024U).bytes.find("spawn-owned-once")),
            (std::string::npos)
        );
        const auto finished = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto finished_ready = finished->get_future();
        const auto repeated = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto repeated_ready = repeated->get_future();
        const auto lease = test_mux_peer::connection_lease(broker);
        const auto mode =
            remote_exec::wire::ExecReleaseMode::committed(output->terminal()->final_offset);
        PoolGate blocked(pool, 1U);
        exec.release_async(spawned_id, lease, mode, [finished](const ExecRpcOutcome& value) {
            finished->set_value(value);
        });
        on_loop(loop, [&]() {
            TEST_ASSERT(output->discarded());
            std::promise<void> after_delete;
            auto posted = after_delete.get_future();
            TEST_ASSERT(pool.post([&after_delete]() { after_delete.set_value(); }));
            blocked.release();
            TEST_ASSERT_FUTURE_READY(posted, std::chrono::seconds(3));
            // File deletion has posted its completion. The second release
            // still sees the session, but will run after the registry erase.
            TEST_ASSERT(exec.find_output(spawned_id) == output);
            exec.release_async(spawned_id, lease, mode, [repeated](const ExecRpcOutcome& value) {
                repeated->set_value(value);
            });
        });
        TEST_ASSERT(!outcome(finished_ready).has_error);
        TEST_ASSERT(!outcome(repeated_ready).has_error);
        TEST_ASSERT(!exec.find_output(spawned_id));

        on_loop(loop, [&]() { loop.stop(); });
        owner.join();
        exec.cancel_all();
        pool.stop();
    }
    test_fs::remove_all(root);
}
