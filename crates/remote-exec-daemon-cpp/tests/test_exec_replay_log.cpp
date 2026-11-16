#include "test_assert.h"

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include <atomic>
#include <cstddef>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include "core/config.h"
#include "exec/exec_replay_log.h"
#include "exec/exec_replay_root.h"
#include "exec/exec_types.h"
#include "exec/transcript_store.h"
#include "test_exec_wire.h"
#include "test_filesystem.h"

namespace {

test_fs::path make_root(const std::string& name) {
    const test_fs::path root = test_fs::unique_test_root(name);
    test_fs::remove_all(root);
    test_fs::create_directories(root);
    return root;
}

void test_window_trims_and_reads_absolute_offsets() {
    const test_fs::path root = make_root("cpp-replay-window");
    ExecReplayLog log((root / "session").string(), 8U);
    TEST_ASSERT(log.append("abcdefgh"));
    TEST_ASSERT(log.append("ijkl"));

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.earliest_offset == 4U);
    TEST_ASSERT(snapshot.total_bytes == 12U);
    TEST_ASSERT(!snapshot.terminal);
    TEST_ASSERT(snapshot.gaps.size() == 1U);
    TEST_ASSERT(snapshot.gaps[0].from_offset == 0U);
    TEST_ASSERT(snapshot.gaps[0].to_offset == 4U);

    const ExecReplayLog::ReadResult all = log.read(0U, 64U);
    TEST_ASSERT(all.from_offset == 4U);
    TEST_ASSERT(all.bytes == "efghijkl");

    const ExecReplayLog::ReadResult tail = log.read(8U, 64U);
    TEST_ASSERT(tail.from_offset == 8U);
    TEST_ASSERT(tail.bytes == "ijkl");

    TEST_ASSERT(test_fs::read_file_bytes(root / "session" / "output.log") == "efghijkl");
}

void test_ack_trim_moves_the_earliest_offset_without_a_gap() {
    const test_fs::path root = make_root("cpp-replay-ack");
    ExecReplayLog log((root / "session").string(), 1024U);
    TEST_ASSERT(log.append("hello world"));
    TEST_ASSERT(log.trim_to(6U, false));

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.earliest_offset == 6U);
    TEST_ASSERT(snapshot.total_bytes == 11U);
    TEST_ASSERT(snapshot.gaps.empty());

    const ExecReplayLog::ReadResult rest = log.read(0U, 64U);
    TEST_ASSERT(rest.from_offset == 6U);
    TEST_ASSERT(rest.bytes == "world");
}

void test_utf8_trim_never_splits_a_character() {
    const test_fs::path root = make_root("cpp-replay-utf8");
    ExecReplayLog log((root / "session").string(), 2U);
    TEST_ASSERT(log.append("a\xc3\xa9"));

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.earliest_offset == 1U);
    TEST_ASSERT(snapshot.total_bytes == 3U);

    const ExecReplayLog::ReadResult rest = log.read(0U, 64U);
    TEST_ASSERT(rest.bytes == "\xc3\xa9");

    const ExecReplayLog::ReadResult partial = log.read(1U, 1U);
    TEST_ASSERT(partial.from_offset == 1U);
    TEST_ASSERT(partial.bytes == "\xc3");
}

void test_finish_records_terminal_state_and_exit_json() {
    const test_fs::path root = make_root("cpp-replay-exit");
    ExecReplayLog log((root / "session").string(), 1024U);
    TEST_ASSERT(log.append("done"));
    const auto terminal = test_exec::terminal(4U, 7, 1250U);
    TEST_ASSERT(log.write_terminal(terminal));
    TEST_ASSERT(!log.terminal());
    log.publish_terminal(terminal);

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.terminal);
    TEST_ASSERT(*snapshot.terminal->outcome.as_exited()->as_code() == 7);
    TEST_ASSERT(!snapshot.terminal->outcome.as_exited()->as_signal());
    TEST_ASSERT(snapshot.terminal->wall_time_ms == 1250U);

    const std::string exit_record = test_fs::read_file_bytes(root / "session" / "exit.json");
    TEST_ASSERT(Json::parse(exit_record) == remote_exec::wire::encode(terminal));
    TEST_ASSERT(exit_record.find("\"wall_time_ms\":1250") != std::string::npos);
}

void test_finish_records_a_signal() {
    const test_fs::path root = make_root("cpp-replay-signal");
    ExecReplayLog log((root / "session").string(), 1024U);
    auto terminal = test_exec::terminal(0U, 137, 20U);
    terminal.outcome =
        remote_exec::wire::SourceOutcome::exited(remote_exec::wire::ProcessExit::signal(9));
    TEST_ASSERT(log.write_terminal(terminal));
    log.publish_terminal(terminal);

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.terminal);
    TEST_ASSERT(*snapshot.terminal->outcome.as_exited()->as_signal() == 9);

    const std::string exit_record = test_fs::read_file_bytes(root / "session" / "exit.json");
    TEST_ASSERT(Json::parse(exit_record) == remote_exec::wire::encode(terminal));
}

void test_retention_floor_blocks_ack_trim() {
    const test_fs::path root = make_root("cpp-replay-retention");
    ExecReplayLog log((root / "session").string(), 1024U);
    TEST_ASSERT(log.append("abcdefgh"));
    log.set_retention_floor(0U);
    TEST_ASSERT(log.trim_to(4U, false));
    TEST_ASSERT(log.earliest_offset() == 0U);
    TEST_ASSERT(log.read(0U, 64U).bytes == "abcdefgh");

    log.clear_retention_floor();
    TEST_ASSERT(log.trim_to(4U, false));
    TEST_ASSERT(log.earliest_offset() == 4U);
    TEST_ASSERT(log.read(0U, 64U).bytes == "efgh");
}

void test_retention_floor_does_not_block_overflow() {
    const test_fs::path root = make_root("cpp-replay-overflow");
    ExecReplayLog log((root / "session").string(), 4U);
    TEST_ASSERT(log.append("abcd"));
    log.set_retention_floor(0U);
    TEST_ASSERT(log.append("efgh"));
    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.earliest_offset == 4U);
    TEST_ASSERT(snapshot.total_bytes == 8U);
    TEST_ASSERT(snapshot.gaps.size() == 1U);
}

void test_discard_removes_the_session_directory() {
    const test_fs::path root = make_root("cpp-replay-discard");
    {
        std::shared_ptr<ExecReplayLog> log(new ExecReplayLog((root / "session").string(), 16U));
        TEST_ASSERT(log->append("temporary"));
        log->mark_discard();
    }
    TEST_ASSERT(!test_fs::exists(root / "session"));
}

void test_replay_root_cleans_other_instances() {
    const test_fs::path root = make_root("cpp-replay-root");
    test_fs::create_directories(root / "daemon" / "inst_stale" / "session");
    ExecReplayConfig config;
    config.dir = root.string();
    config.window_bytes = 1024U;
    config.total_bytes = 4096U;
    ExecReplayRoot replay_root(config, "daemon", "inst_current");
    std::shared_ptr<ExecReplayLog> log = replay_root.open("session");
    TEST_ASSERT(log->append("ok"));

    TEST_ASSERT(!test_fs::exists(root / "daemon" / "inst_stale"));
    TEST_ASSERT(
        test_fs::read_file_bytes(root / "daemon" / "inst_current" / "session" / "output.log")
        == "ok"
    );
}

void test_transcript_logical_gaps_preserve_physical_prefix_and_terminal_status() {
    const auto root = make_root("cpp-transcript-source-gaps");
    TranscriptStore::Config config;
    config.dir = root.string();
    std::string error;
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.open_session("prefix", &opened, &error));
        TEST_ASSERT(store.append("prefix", 0U, "pre", nullptr, &error));
        TEST_ASSERT(store.record_gap("prefix", 3U, 100U, "replay_overflow", &error));
        TEST_ASSERT(store.append("prefix", 100U, "END", nullptr, &error));
        TEST_ASSERT(store.record_gap("prefix", 0U, 100U, "replay_overflow", &error));
        std::string bytes;
        std::uint64_t from, total, earliest, file;
        TEST_ASSERT(
            store.read("prefix", 0U, 100U, &bytes, &from, &total, &earliest, &error, &file)
        );
        TEST_ASSERT(bytes == "pre" && from == 0U && file == 0U && total == 103U);
        TEST_ASSERT(
            store.read("prefix", 3U, 100U, &bytes, &from, &total, &earliest, &error, &file)
        );
        TEST_ASSERT(bytes == "END" && from == 100U && file == 3U && total == 103U);
        TEST_ASSERT(store.seal("prefix", test_exec::seal(103U), &error));
        TEST_ASSERT(store.open_session("tail", &opened, &error));
        TEST_ASSERT(store.record_gap("tail", 0U, 100U, "replay_overflow", &error));
        TEST_ASSERT(store.append("tail", 100U, "END", nullptr, &error));
    }
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.open_session("prefix", &opened, &error));
        TEST_ASSERT(
            opened.seal && opened.seal->captured_through == 103U && opened.received_offset == 103U
        );
        TEST_ASSERT(test_fs::read_file_bytes(test_fs::path(opened.path)) == "preEND");
        TEST_ASSERT(store.open_session("tail", &opened, &error));
        TEST_ASSERT(opened.received_offset == 103U);
        TEST_ASSERT(test_fs::read_file_bytes(test_fs::path(opened.path)) == "END");
    }
}

void test_replay_changes_notify_only_on_real_progress() {
    const auto root = make_root("cpp-replay-notifications");
    ExecReplayLog log((root / "session").string(), 1024U);
    unsigned changed = 0U;
    const auto subscription = log.subscribe([&changed]() { ++changed; });
    TEST_ASSERT(log.version() == 0U && changed == 0U);
    TEST_ASSERT(log.append("data"));
    TEST_ASSERT(changed == 1U);
    TEST_ASSERT(log.write_terminal(test_exec::terminal(4U)));
    log.publish_terminal(test_exec::terminal(4U));
    TEST_ASSERT(changed == 2U);
    log.unsubscribe(subscription);
    log.mark_discard();
    TEST_ASSERT(changed == 2U);
}

void test_discard_requires_actual_file_removal_and_can_retry() {
    const auto root = make_root("cpp-replay-cleanup-retry");
    const auto session = root / "session";
    ExecReplayLog log(session.string(), 1024U);
    TEST_ASSERT(log.append("data"));
    TEST_ASSERT(log.write_terminal(test_exec::terminal(4U)));
    log.publish_terminal(test_exec::terminal(4U));
    test_fs::remove_all(session / "exit.json");
    test_fs::create_directories(session / "exit.json");
    test_fs::write_file_bytes(session / "exit.json" / "blocker", "keep");
    log.mark_discard();
    TEST_ASSERT(!log.discard_files());
    TEST_ASSERT(test_fs::exists(session / "exit.json" / "blocker"));
    test_fs::remove_all(session / "exit.json");
    TEST_ASSERT(log.discard_files());
    TEST_ASSERT(!test_fs::exists(session));
    TEST_ASSERT(log.discard_files());
}

void test_capture_acceptance_wakes_without_polling_and_completes_once() {
    const auto acceptance = std::make_shared<ExecCaptureAcceptance>();
    const auto entered = std::make_shared<std::promise<void>>();
    auto entered_ready = entered->get_future();
    const auto done = std::make_shared<std::promise<void>>();
    auto ready = done->get_future();
    std::thread reader([acceptance, entered, done]() {
        entered->set_value();
        acceptance->wait();
        done->set_value();
    });
    TEST_ASSERT(entered_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(ready.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
    // Capture completion and cancellation can race for the same producer.
    std::thread capture([acceptance]() { acceptance->accept(); });
    acceptance->accept();
    capture.join();
    TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    reader.join();
    acceptance->accept(); // A later retirement/shutdown wake is harmless.
    acceptance->wait();
}

void test_seal_preserves_typed_failure_and_rejects_conflicts() {
    const auto root = make_root("cpp-transcript-seal");
    TranscriptStore::Config config;
    config.dir = root.string();
    TranscriptStore store(config);
    TranscriptOpenResult opened;
    std::string error;
    TEST_ASSERT(store.open_session("source", &opened, &error));
    TEST_ASSERT(store.append("source", 0U, "pre", nullptr, &error));
    auto seal = test_exec::seal(10U);
    seal.captured_through = 3U;
    TEST_ASSERT(!store.seal("source", seal, &error)); // A normal exit requires all output.
    remote_exec::wire::CaptureFailure failure;
    failure.error.kind = "internal";
    failure.error.code = "internal_error";
    failure.error.message = "capture write failed";
    auto terminal = test_exec::terminal(10U);
    terminal.outcome = remote_exec::wire::SourceOutcome::capture_failed(failure);
    seal.completion = remote_exec::wire::BrokerCompletion::captured(terminal);
    TEST_ASSERT(store.seal("source", seal, &error));
    TEST_ASSERT(store.seal("source", seal, &error));
    auto conflict = seal;
    conflict.completion =
        remote_exec::wire::BrokerCompletion::source_lost(remote_exec::wire::ExecSourceLost());
    TEST_ASSERT(!store.seal("source", conflict, &error));
    TEST_ASSERT(!store.append("source", 3U, "late", nullptr, &error));
    TEST_ASSERT(!store.record_gap("source", 3U, 10U, "replay_overflow", &error));
    TranscriptStore reopened(config);
    TEST_ASSERT(reopened.open_session("source", &opened, &error));
    TEST_ASSERT(
        opened.seal && remote_exec::wire::encode(*opened.seal) == remote_exec::wire::encode(seal)
    );
    // Failure to persist never publishes a seal or acknowledges it as saved.
    TEST_ASSERT(store.open_session("blocked", &opened, &error));
    const auto temporary = root / "session-blocked.json.tmp";
    test_fs::create_directories(temporary);
    test_fs::write_file_bytes(temporary / "blocker", "keep");
    TEST_ASSERT(!store.seal("blocked", test_exec::seal(0U), &error));
    // Opening also persists the refreshed metadata, so the same real I/O
    // failure must stay visible until its cause is removed.
    TEST_ASSERT(!store.open_session("blocked", &opened, &error));
    test_fs::remove_all(temporary);
    TEST_ASSERT(store.open_session("blocked", &opened, &error));
    TEST_ASSERT(!opened.seal);
    TEST_ASSERT(store.seal("blocked", test_exec::seal(0U), &error));
#ifndef _WIN32
    if (test_fs::exists(test_fs::path("/dev/full"))) {
        TEST_ASSERT(store.open_session("close-failure", &opened, &error));
        const auto temporary = root / "session-close-failure.json.tmp";
        test_fs::create_symlink(test_fs::path("/dev/full"), temporary);
        TEST_ASSERT(!store.seal("close-failure", test_exec::seal(0U), &error));
        test_fs::remove_all(temporary);
        TEST_ASSERT(store.open_session("close-failure", &opened, &error));
        TEST_ASSERT(!opened.seal);
        TEST_ASSERT(store.seal("close-failure", test_exec::seal(0U), &error));
    }
#endif
}

#ifndef _WIN32
void test_source_io_waits_for_pool_capacity_and_serializes_work() {
    const auto root = make_root("cpp-replay-io-owner");
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    BlockingPool pool(1U, 1U);
    const auto entered = std::make_shared<std::promise<void>>();
    auto entered_ready = entered->get_future();
    const auto release = std::make_shared<std::promise<void>>();
    const auto released = release->get_future().share();
    TEST_ASSERT(pool.post([entered, released]() {
        entered->set_value();
        released.wait();
    }));
    TEST_ASSERT(entered_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(pool.post([]() {})); // Fill the worker queue as well.
    const auto output = std::make_shared<ExecReplayLog>((root / "session").string(), 1024U);
    output->configure_io(&loop, &pool);
    std::atomic<unsigned> completed(0U);
    std::thread owner([&loop]() { loop.run(); });
    output->enqueue_io([output, &completed]() {
        TEST_ASSERT(output->append("first"));
        TEST_ASSERT(++completed == 1U);
    });
    output->enqueue_io([output, &completed]() {
        TEST_ASSERT(output->read(0U, 100U).bytes == "first");
        TEST_ASSERT(output->append("second"));
        TEST_ASSERT(++completed == 2U);
    });
    const auto done = std::make_shared<std::promise<void>>();
    auto ready = done->get_future();
    output->enqueue_io([output, &loop, &completed, done]() {
        const auto terminal = test_exec::terminal(11U);
        TEST_ASSERT(output->write_terminal(terminal));
        TEST_ASSERT(!output->terminal());
        TEST_ASSERT(++completed == 3U);
        loop.post([output, terminal, done]() {
            output->publish_terminal(terminal);
            done->set_value();
        });
    });
    TEST_ASSERT(completed.load() == 0U);
    TEST_ASSERT(!output->terminal());
    release->set_value();
    TEST_ASSERT(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(output->terminal() && output->terminal()->final_offset == 11U);
    TEST_ASSERT(output->read(0U, 100U).bytes == "firstsecond");
    // Merely leaving a terminal source idle does not enqueue more disk work.
    const auto drained = std::make_shared<std::promise<void>>();
    auto drained_ready = drained->get_future();
    loop.post([&loop, drained]() { loop.post([drained]() { drained->set_value(); }); });
    TEST_ASSERT(drained_ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(completed.load() == 3U);
    loop.stop();
    owner.join();
}
#endif

} // namespace

int main() {
    test_capture_acceptance_wakes_without_polling_and_completes_once();
    test_seal_preserves_typed_failure_and_rejects_conflicts();
#ifndef _WIN32
    test_source_io_waits_for_pool_capacity_and_serializes_work();
#endif
    test_discard_requires_actual_file_removal_and_can_retry();
    test_transcript_logical_gaps_preserve_physical_prefix_and_terminal_status();
    test_replay_changes_notify_only_on_real_progress();
    test_window_trims_and_reads_absolute_offsets();
    test_ack_trim_moves_the_earliest_offset_without_a_gap();
    test_utf8_trim_never_splits_a_character();
    test_finish_records_terminal_state_and_exit_json();
    test_finish_records_a_signal();
    test_retention_floor_blocks_ack_trim();
    test_retention_floor_does_not_block_overflow();
    test_discard_removes_the_session_directory();
    test_replay_root_cleans_other_instances();
    return 0;
}
