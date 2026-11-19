#pragma once

#include "rpc/exec_request_utils.h"
#include "test_commands.h"
#include "test_mux_peer.h"

inline void test_exec_start_payload_ownership() {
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
            TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
            return ready.get();
        };
        const auto start = [&](remote_exec::wire::ExecStartRequest request) {
            const auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
            auto ready = done->get_future();
            exec.start_async(
                remote_exec::wire::ExecOpen::start(std::move(request)),
                broker,
                [done](const ExecRpcOutcome& value) { done->set_value(value); }
            );
            return outcome(ready);
        };
        {
            PoolGate blocked(pool, 1U);
            remote_exec::wire::ExecStartRequest request;
            request.cmd = "echo cancelled > queued-started.txt";
            auto open = remote_exec::wire::ExecOpen::start(std::move(request));
            const auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
            auto ready = done->get_future();
            const auto interest =
                exec.start_async(std::move(open), broker, [done](const ExecRpcOutcome& value) {
                    done->set_value(value);
                });
            TEST_ASSERT(!open.as_start()); // Queue owns the sole wire payload.
            on_loop(loop, [&]() { interest->cancel(); });
            blocked.release();
            const auto result = outcome(ready);
            TEST_ASSERT(result.has_error && result.error.code == "request_timeout");
            drain_pool_work(pool, loop);
            TEST_ASSERT(!test_fs::exists(root / "queued-started.txt"));
        }

        remote_exec::wire::ExecStartRequest request;
        request.cmd = test_commands::delay_command(30000U);
        const auto first = start(std::move(request));
        TEST_ASSERT(!first.has_error);
        const auto id = first.response.daemon_session_id;
        TEST_ASSERT(exec.adopt_session(id, broker));
        const auto source = exec.find_output(id);
        TEST_ASSERT(source && !source->terminal());

        // Validate before selecting any capacity victim. A large rejected
        // command must neither spawn nor evict the running source.
        request = remote_exec::wire::ExecStartRequest();
        request.cmd.assign(1024U * 1024U, 'x');
        request.login.has = true;
        request.login.value = true;
        const auto invalid = start(std::move(request));
        TEST_ASSERT(invalid.has_error && invalid.error.code == "login_shell_disabled");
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
                        TEST_ASSERT(wire_bytes == 0U);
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
                broker,
                [done](const ExecRpcOutcome& value) { done->set_value(value); }
            );
            const auto prepared = wait_prepared(interest);
            TEST_ASSERT(prepared.lock()->cmd.size() == 1024U * 1024U);
            TEST_ASSERT(
                ready.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout
            );
            interest->cancel();
            const auto result = outcome(ready);
            TEST_ASSERT(result.has_error && result.error.code == "request_timeout");
            on_loop(loop, []() {});
            TEST_ASSERT(prepared.expired());
        }

        request = remote_exec::wire::ExecStartRequest();
        request.cmd = "echo spawn-owned-once";
        const auto done = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto ready = done->get_future();
        const auto interest = exec.start_async(
            remote_exec::wire::ExecOpen::start(std::move(request)),
            broker,
            [done](const ExecRpcOutcome& value) { done->set_value(value); }
        );
        const auto prepared = wait_prepared(interest);
        source->unsubscribe(subscription);
        const auto released = std::make_shared<std::promise<void>>();
        auto release_ready = released->get_future();
        exec.abandon_async(id, [released]() { released->set_value(); });
        TEST_ASSERT(release_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        const auto spawned = outcome(ready);
        TEST_ASSERT(!spawned.has_error);
        TEST_ASSERT(prepared.expired());
        const auto spawned_id = spawned.response.daemon_session_id;
        TEST_ASSERT(exec.adopt_session(spawned_id, broker));
        const auto output = exec.find_output(spawned_id);
        const auto deadline = platform::monotonic_ms() + 3000U;
        while (!output->terminal() && platform::monotonic_ms() < deadline)
            platform::sleep_ms(1U);
        TEST_ASSERT(output->terminal());
        TEST_ASSERT(output->read(0U, 1024U).bytes.find("spawn-owned-once") != std::string::npos);
        const auto finished = std::make_shared<std::promise<ExecRpcOutcome>>();
        auto finished_ready = finished->get_future();
        exec.release_async(
            spawned_id,
            broker,
            remote_exec::wire::ExecReleaseMode::committed(output->terminal()->final_offset),
            [finished](const ExecRpcOutcome& value) { finished->set_value(value); }
        );
        TEST_ASSERT(!outcome(finished_ready).has_error);
        TEST_ASSERT(!exec.find_output(spawned_id));

        on_loop(loop, [&]() { loop.stop(); });
        owner.join();
        exec.cancel_all();
        pool.stop();
    }
    test_fs::remove_all(root);
}
