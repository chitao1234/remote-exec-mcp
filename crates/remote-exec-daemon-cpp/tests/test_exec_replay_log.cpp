#include "test_assert.h"

#include <cstddef>
#include <memory>
#include <string>

#include "core/config.h"
#include "exec/exec_replay_log.h"
#include "exec/exec_replay_root.h"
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
    TEST_ASSERT(!snapshot.finished);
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
    TEST_ASSERT(log.finish(7, 0, 1250U));

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.finished);
    TEST_ASSERT(snapshot.exit_code == 7);
    TEST_ASSERT(!snapshot.signaled);
    TEST_ASSERT(snapshot.wall_time_ms == 1250U);

    const std::string exit_record = test_fs::read_file_bytes(root / "session" / "exit.json");
    TEST_ASSERT(exit_record.find("\"exit_code\":7") != std::string::npos);
    TEST_ASSERT(exit_record.find("\"signal\":null") != std::string::npos);
    TEST_ASSERT(exit_record.find("\"wall_time_ms\":1250") != std::string::npos);
}

void test_finish_records_a_signal() {
    const test_fs::path root = make_root("cpp-replay-signal");
    ExecReplayLog log((root / "session").string(), 1024U);
    TEST_ASSERT(log.finish(137, 9, 20U));

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.finished);
    TEST_ASSERT(snapshot.signaled);

    const std::string exit_record = test_fs::read_file_bytes(root / "session" / "exit.json");
    TEST_ASSERT(exit_record.find("\"exit_code\":null") != std::string::npos);
    TEST_ASSERT(exit_record.find("\"signal\":9") != std::string::npos);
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

} // namespace

int main() {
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
