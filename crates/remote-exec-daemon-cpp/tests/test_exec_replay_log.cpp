#include "platform/platform_macro.h"
#include "test_assert.h"

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/exception_message.h"
#include "core/stdio_retry.h"
#include "core/utf8_text.h"
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <future>
#include <limits>
#include <memory>
#include <string>
#include <thread>

#include "core/config.h"
#include "core/state_lock.h"
#include "exec/exec_replay_log.h"
#include "exec/exec_replay_root.h"
#include "exec/exec_types.h"
#ifdef REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
#include "exec/transcript_store.h"
#endif
#include "generated/store_layouts.h"
#include "platform/path_utils.h"
#include "test_exec_wire.h"
#include "test_filesystem.h"

namespace {

test_fs::path make_root(const std::string& name) {
    const test_fs::path root = test_fs::unique_test_root(name);
    test_fs::remove_all(root);
    test_fs::create_directories(root);
    return root;
}

#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
namespace disk_layout = remote_exec::store_layouts::cpp_transcript;
const std::string& transcript_test_broker_id() {
    static const std::string id = "00000000-0000-4000-8000-0000000000a1";
    return id;
}
test_fs::path transcript_owner_directory(const test_fs::path& root, const std::string& broker_id) {
    return test_fs::path::physical(path_utils::join_path(root.string(), broker_id));
}
remote_exec::id_tlv::store::Record read_disk_record(
    const test_fs::path& path,
    std::uint16_t* minor = nullptr
) {
    const auto bytes = test_fs::read_file_bytes(path);
    std::uint16_t found_minor;
    remote_exec::id_tlv::View body;
    std::string error;
    TEST_ASSERT(
        remote_exec::id_tlv::store::decode_file(
            bytes,
            disk_layout::MAGIC,
            disk_layout::MAJOR,
            &found_minor,
            &body,
            &error
        )
    );
    remote_exec::id_tlv::store::Record fields;
    TEST_ASSERT(fields.read(body, &error));
    if (minor)
        *minor = found_minor;
    return fields;
}
#endif

void test_window_trims_and_reads_absolute_offsets() {
    const test_fs::path root = make_root("cpp-replay-window");
    ExecReplayLog log((root / "00000000.bin").string(), 8U);
    TEST_ASSERT(log.append("abcdefgh"));
    TEST_ASSERT(log.append("ijkl"));

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT_EQ((snapshot.earliest_offset), (4U));
    TEST_ASSERT_EQ((snapshot.total_bytes), (12U));
    TEST_ASSERT(!snapshot.terminal);

    const ExecReplayLog::ReadResult all = log.read(0U, 64U);
    TEST_ASSERT_EQ((all.from_offset), (4U));
    TEST_ASSERT_EQ((all.bytes), ("efghijkl"));

    const ExecReplayLog::ReadResult tail = log.read(8U, 64U);
    TEST_ASSERT_EQ((tail.from_offset), (8U));
    TEST_ASSERT_EQ((tail.bytes), ("ijkl"));

    // The private replay file is circular, not the agent-facing transcript.
    TEST_ASSERT(test_fs::read_file_bytes(root / "00000000.bin").size() <= 11U);
}

void test_circular_replay_wraps_utf8_and_acknowledges_without_rewriting() {
    const auto root = make_root("cpp-replay-circular");
    ExecReplayLog log((root / "00000000.bin").string(), 17U);
    std::string produced;
    for (unsigned i = 0U; i < 100U; ++i) {
        const std::string text = std::to_string(i) + "\xc3\xa9\xf0\x9f\x99\x82";
        produced += text;
        TEST_ASSERT(log.append(text));
        const auto snapshot = log.snapshot();
        TEST_ASSERT_EQ(
            (log.read(0U, produced.size()).bytes),
            (produced.substr(snapshot.earliest_offset))
        );
        TEST_ASSERT(snapshot.total_bytes - snapshot.earliest_offset <= 20U);
    }
    const auto path = root / "00000000.bin";
    const auto before = test_fs::read_file_bytes(path);
    TEST_ASSERT(before.size() <= 20U);
    TEST_ASSERT(log.trim_to(log.total_bytes()));
    TEST_ASSERT(log.read(0U, 100U).bytes.empty());
    TEST_ASSERT_EQ((test_fs::read_file_bytes(path)), (before));
    TEST_ASSERT(!test_fs::exists(root / "00000000.tmp"));
    TEST_ASSERT(log.append("after-ack"));
    TEST_ASSERT_EQ((log.read(produced.size(), 100U).bytes), ("after-ack"));
}

void test_tiny_replay_windows_keep_complete_unicode_characters() {
    const auto root = make_root("cpp-replay-tiny-utf8");
    std::string text;
    for (unsigned i = 0U; i < 100U; ++i)
        text += "a\xc3\xa9\xf0\x9f\x99\x82";
    for (unsigned window = 1U; window < 16U; ++window) {
        ExecReplayLog log((root / (std::to_string(window) + ".bin")).string(), window);
        TEST_ASSERT(log.append(text));
        const auto snapshot = log.snapshot();
        TEST_ASSERT_NE(
            ((static_cast<unsigned char>(text[snapshot.earliest_offset]) & 0xC0U)),
            (0x80U)
        );
        TEST_ASSERT_EQ((log.read(0U, 100U).bytes), (text.substr(snapshot.earliest_offset)));
        TEST_ASSERT(snapshot.total_bytes - snapshot.earliest_offset <= window + 3U);
    }
}

void test_large_appends_keep_a_small_private_file() {
    const auto root = make_root("cpp-replay-large-append");
    ExecReplayLog log((root / "00000000.bin").string(), 8U);
    for (unsigned i = 0U; i < 100U; ++i) {
        TEST_ASSERT(log.append(std::string(65536U, 'x')));
        TEST_ASSERT_EQ((log.read(0U, 100U).bytes), ("xxxxxxxx"));
        TEST_ASSERT(log.trim_to(log.total_bytes()));
    }
    TEST_ASSERT(test_fs::read_file_bytes(root / "00000000.bin").size() <= 11U);
}

void test_live_file_append_preserves_replay_and_utf8_boundaries() {
    const auto root = make_root("cpp-replay-live");
    ExecReplayLog log((root / "00000000.bin").string(), 64U);
    const auto subscription = log.subscribe([]() {});
    const std::string text = "\xc3\xa9" + std::string(24U, 'x');
    std::string captured = text;
    TEST_ASSERT(log.append(std::move(captured)));
    TEST_ASSERT(captured.empty());
    TEST_ASSERT_EQ((log.read(0U, text.size()).bytes), (text));
    TEST_ASSERT_EQ((log.read(0U, text.size()).bytes), (text));

    const auto offset = log.total_bytes();
    captured = text;
    TEST_ASSERT(log.append(std::move(captured)));
    TEST_ASSERT(captured.empty());
    const auto partial = log.read(offset, 1U);
    TEST_ASSERT_EQ((partial.from_offset), (offset));
    TEST_ASSERT_EQ((partial.bytes), ("\xc3\xa9"));
    TEST_ASSERT(log.trim_to(offset + 2U));
    const auto remaining = log.read(offset, text.size());
    TEST_ASSERT_EQ((remaining.from_offset), (offset + 2U));
    TEST_ASSERT_EQ((remaining.bytes), (text.substr(2U)));

    const auto unrequested_offset = log.total_bytes();
    captured = text;
    TEST_ASSERT(log.append(std::move(captured)));
    TEST_ASSERT(captured.empty());
    TEST_ASSERT_EQ((log.read(unrequested_offset, text.size()).bytes), (text));

    const auto pending_offset = log.total_bytes();
    captured = text;
    TEST_ASSERT(log.append(std::move(captured)));
    TEST_ASSERT(captured.empty());
    TEST_ASSERT(log.discard_files());
    bool read_failed = false;
    try {
        (void)log.read(pending_offset, text.size());
    } catch (const std::runtime_error&) {
        read_failed = true;
    }
    TEST_ASSERT(read_failed);
    log.unsubscribe(subscription);
}

void test_live_file_cache_survives_reads_before_latest_append() {
    const auto root = make_root("cpp-replay-latest-append");
    ExecReplayLog log((root / "00000000.bin").string(), 64U);
    const auto subscription = log.subscribe([]() {});
    std::string first("first");
    TEST_ASSERT(log.append(std::move(first)));
    std::string latest("second");
    TEST_ASSERT(log.append(std::move(latest)));
    TEST_ASSERT(latest.empty());

    TEST_ASSERT_EQ((log.read(0U, 5U).bytes), ("first"));
    TEST_ASSERT_EQ((log.read(5U, 6U).bytes), ("second"));
    TEST_ASSERT_EQ((log.read(5U, 6U).bytes), ("second"));

    log.unsubscribe(subscription);
    std::string uncached("third");
    TEST_ASSERT(log.append(std::move(uncached)));
    TEST_ASSERT_EQ((uncached), ("third"));
    TEST_ASSERT_EQ((log.read(11U, 5U).bytes), ("third"));
}

void test_memory_replay_is_bounded_and_notified_without_creating_a_file() {
    ExecReplayLog log(8U);
    std::atomic<unsigned> notifications(0U);
    const auto subscription = log.subscribe([&notifications]() { ++notifications; });
    TEST_ASSERT(log.path().empty());
    TEST_ASSERT(log.append(std::string("a\xc3\xa9\xf0\x9f\x99\x82z")));
    TEST_ASSERT(log.append("tail"));

    const auto snapshot = log.snapshot();
    TEST_ASSERT_EQ((snapshot.total_bytes), (12U));
    TEST_ASSERT(snapshot.earliest_offset > 0U);
    TEST_ASSERT_EQ((log.read(0U, 32U).bytes), ("\xf0\x9f\x99\x82ztail"));
    TEST_ASSERT_NE(((static_cast<unsigned char>(log.read(0U, 32U).bytes[0]) & 0xC0U)), (0x80U));
    TEST_ASSERT(notifications.load() >= 2U);
    TEST_ASSERT(log.finish_capture());
    TEST_ASSERT(!log.terminal());
    log.unsubscribe(subscription);
    log.mark_discard();
    TEST_ASSERT(log.discard_files());
    TEST_ASSERT_EQ((log.total_bytes()), (12U));
    TEST_ASSERT(log.read(0U, 32U).bytes.empty());
}

void test_memory_replay_root_does_not_create_its_configured_directory() {
    const auto root = make_root("cpp-replay-memory-root");
    const auto unused = root / "must-not-exist";
    ExecReplayConfig config;
    config.storage = ExecReplayStorage::Memory;
    config.dir = unused.string();
    config.window_bytes = 1024U;
    config.total_bytes = 4096U;
    ExecReplayRoot replay(config, "memory-daemon");
    const auto output = replay.open();
    TEST_ASSERT(output->path().empty());
    TEST_ASSERT(!test_fs::exists(unused));
    TEST_ASSERT(output->append("kept in memory"));
    TEST_ASSERT_EQ((output->read(0U, 100U).bytes), ("kept in memory"));
}

void test_ack_trim_moves_the_earliest_offset() {
    const test_fs::path root = make_root("cpp-replay-ack");
    ExecReplayLog log((root / "00000000.bin").string(), 1024U);
    TEST_ASSERT(log.append("hello world"));
    TEST_ASSERT(log.trim_to(6U));

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT_EQ((snapshot.earliest_offset), (6U));
    TEST_ASSERT_EQ((snapshot.total_bytes), (11U));

    const ExecReplayLog::ReadResult rest = log.read(0U, 64U);
    TEST_ASSERT_EQ((rest.from_offset), (6U));
    TEST_ASSERT_EQ((rest.bytes), ("world"));
}

void test_utf8_trim_never_splits_a_character() {
    const test_fs::path root = make_root("cpp-replay-utf8");
    ExecReplayLog log((root / "00000000.bin").string(), 2U);
    TEST_ASSERT(log.append("a\xc3\xa9"));

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT_EQ((snapshot.earliest_offset), (1U));
    TEST_ASSERT_EQ((snapshot.total_bytes), (3U));

    const ExecReplayLog::ReadResult rest = log.read(0U, 64U);
    TEST_ASSERT_EQ((rest.bytes), ("\xc3\xa9"));

    const ExecReplayLog::ReadResult partial = log.read(1U, 1U);
    TEST_ASSERT_EQ((partial.from_offset), (1U));
    TEST_ASSERT_EQ((partial.bytes), ("\xc3\xa9"));
}

void test_replay_chunk_boundaries_preserve_unicode() {
    const auto root = make_root("cpp-replay-chunk-utf8");
    ExecReplayLog log((root / "00000000.bin").string(), 512U * 1024U);
    const std::string text = "a\xc3\xa9\xf0\x9f\x99\x82\xe4\xb8\xadtail";
    TEST_ASSERT(log.append(text));
    for (std::size_t limit = 1U; limit <= 5U; ++limit) {
        std::string received;
        std::uint64_t offset = 0U;
        while (offset < text.size()) {
            const auto read = log.read(offset, limit);
            TEST_ASSERT_EQ((read.from_offset), (offset));
            TEST_ASSERT(!read.bytes.empty());
            TEST_ASSERT(
                utf8_text::valid(
                    reinterpret_cast<const std::uint8_t*>(read.bytes.data()),
                    read.bytes.size()
                )
            );
            received += read.bytes;
            offset += read.bytes.size();
        }
        TEST_ASSERT_EQ((received), (text));
    }
    for (const auto limit : {64U * 1024U, 256U * 1024U}) {
        const auto prefix = log.total_bytes();
        const std::string complete(limit - 1U, 'x');
        TEST_ASSERT(log.append(complete + "\xc3\xa9\xf0\x9f\x99\x82"));
        const auto first = log.read(prefix, limit);
        TEST_ASSERT_EQ((first.from_offset), (prefix));
        TEST_ASSERT_EQ((first.bytes), (complete));
        const auto second = log.read(prefix + first.bytes.size(), limit);
        TEST_ASSERT_EQ((second.from_offset), (prefix + complete.size()));
        TEST_ASSERT_EQ((second.bytes), ("\xc3\xa9\xf0\x9f\x99\x82"));
    }
}

void test_bulk_stdio_write_preserves_binary_bytes_and_reports_failure() {
    const auto root = make_root("cpp-stdio-bulk-write");
    const auto path = root / "bytes.bin";
    std::string bytes(2U * 64U * 1024U + 17U, '\0');
    for (std::size_t i = 0U; i < bytes.size(); ++i)
        bytes[i] = static_cast<char>(i % 251U);
    {
        ScopedFile output(test_fs::open_file(path, "wb"));
        TEST_ASSERT(output.valid());
        TEST_ASSERT(stdio_retry::fwrite_all(output.get(), nullptr, 0U));
        TEST_ASSERT(stdio_retry::fwrite_all(output.get(), bytes.data(), bytes.size()));
        TEST_ASSERT_EQ((output.close()), (0));
    }
    TEST_ASSERT_EQ((test_fs::read_file_bytes(path)), (bytes));
    {
        ScopedFile input(test_fs::open_file(path, "rb"));
        TEST_ASSERT(input.valid());
        TEST_ASSERT(!stdio_retry::fwrite_all(input.get(), bytes.data(), bytes.size()));
        TEST_ASSERT(std::ferror(input.get()));
    }
    TEST_ASSERT_EQ((test_fs::read_file_bytes(path)), (bytes));
    test_fs::remove_all(root);
}

void test_large_replay_write_crosses_ring_and_utf8_boundaries() {
    const auto root = make_root("cpp-replay-bulk-wrap");
    const auto path = root / "bytes.bin";
    {
        const std::size_t window = 3U * 64U * 1024U + 13U;
        ExecReplayLog log(path.string(), window);
        std::string text(2U * 64U * 1024U - 1U, 'a');
        TEST_ASSERT(log.append(text));
        std::string next(64U * 1024U - 1U, 'b');
        next += "\xe4\xb8\xad\xf0\x9f\x99\x82";
        next.append(64U * 1024U + 7U, 'c');
        TEST_ASSERT(log.append(next));
        text += next;
        const auto snapshot = log.snapshot();
        TEST_ASSERT_EQ((snapshot.total_bytes), (text.size()));
        TEST_ASSERT(snapshot.earliest_offset > 0U);
        const auto read = log.read(0U, text.size());
        TEST_ASSERT_EQ((read.from_offset), (snapshot.earliest_offset));
        TEST_ASSERT_EQ((read.bytes), (text.substr(snapshot.earliest_offset)));
        TEST_ASSERT(test_fs::read_file_bytes(path).size() <= window + 3U);
    }
    test_fs::remove_all(root);
}

#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
void test_bulk_transcript_append_preserves_overlap_and_offsets() {
    const auto root = make_root("cpp-transcript-bulk-append");
    TranscriptStore::Config config;
    config.dir = root.string();
    std::string bytes(64U * 1024U - 1U, 'a');
    bytes += "\xe4\xb8\xad\xf0\x9f\x99\x82";
    bytes.append(64U * 1024U + 9U, 'b');
    const auto tail = bytes.substr(64U * 1024U - 1U) + "tail";
    const auto expected = bytes + "tail";
    std::string error;
    TranscriptOpenResult opened;
    {
        TranscriptStore store(config);
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "bulk", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "bulk", 0U, bytes, &error));
        TEST_ASSERT(
            store.append(transcript_test_broker_id(), "bulk", 64U * 1024U - 1U, tail, &error)
        );
        std::uint64_t earliest = 0U, total = 0U;
        TEST_ASSERT(store.offsets(transcript_test_broker_id(), "bulk", &earliest, &total, &error));
        TEST_ASSERT(earliest == 0U && total == expected.size());
        TEST_ASSERT(
            store.seal(transcript_test_broker_id(), "bulk", test_exec::seal(total), &error)
        );
    }
    {
        TranscriptStore store(config);
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "bulk", &opened, &error));
        TEST_ASSERT_EQ((opened.total_bytes), (expected.size()));
        std::string read;
        std::uint64_t from = 0U, total = 0U, earliest = 0U;
        TEST_ASSERT(store.read(
            transcript_test_broker_id(),
            "bulk",
            0U,
            expected.size(),
            &read,
            &from,
            &total,
            &earliest,
            &error
        ));
        TEST_ASSERT(from == 0U && total == expected.size() && read == expected);
    }
    test_fs::remove_all(root);
}
#endif

void test_finish_publishes_terminal_without_a_disk_shadow() {
    const test_fs::path root = make_root("cpp-replay-exit");
    ExecReplayLog log((root / "00000000.bin").string(), 1024U);
    TEST_ASSERT(log.append("done"));
    const auto terminal = test_exec::terminal(4U, 7, 1250U);
    TEST_ASSERT(log.finish_capture());
    TEST_ASSERT(!log.terminal());
    log.publish_terminal(terminal);

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.terminal);
    TEST_ASSERT_EQ((*snapshot.terminal->outcome.as_exited()->as_code()), (7));
    TEST_ASSERT(!snapshot.terminal->outcome.as_exited()->as_signal());
    TEST_ASSERT_EQ((snapshot.terminal->wall_time_ms), (1250U));

    TEST_ASSERT(!test_fs::exists(root / "exit.json"));
    TEST_ASSERT_EQ((test_fs::read_file_bytes(root / "00000000.bin")), ("done"));
}

void test_finish_records_a_signal() {
    const test_fs::path root = make_root("cpp-replay-signal");
    ExecReplayLog log((root / "00000000.bin").string(), 1024U);
    auto terminal = test_exec::terminal(0U, 137, 20U);
    terminal.outcome =
        remote_exec::wire::SourceOutcome::exited(remote_exec::wire::ProcessExit::signal(9));
    TEST_ASSERT(log.finish_capture());
    log.publish_terminal(terminal);

    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT(snapshot.terminal);
    TEST_ASSERT_EQ((*snapshot.terminal->outcome.as_exited()->as_signal()), (9));

    TEST_ASSERT(!test_fs::exists(root / "exit.json"));
}

void test_retention_floor_blocks_ack_trim() {
    const test_fs::path root = make_root("cpp-replay-retention");
    ExecReplayLog log((root / "00000000.bin").string(), 1024U);
    TEST_ASSERT(log.append("abcdefgh"));
    log.set_retention_floor(0U);
    TEST_ASSERT(log.trim_to(4U));
    TEST_ASSERT_EQ((log.earliest_offset()), (0U));
    TEST_ASSERT_EQ((log.read(0U, 64U).bytes), ("abcdefgh"));

    log.clear_retention_floor();
    TEST_ASSERT(log.trim_to(4U));
    TEST_ASSERT_EQ((log.earliest_offset()), (4U));
    TEST_ASSERT_EQ((log.read(0U, 64U).bytes), ("efgh"));
}

void test_retention_floor_does_not_block_overflow() {
    const test_fs::path root = make_root("cpp-replay-overflow");
    ExecReplayLog log((root / "00000000.bin").string(), 4U);
    TEST_ASSERT(log.append("abcd"));
    log.set_retention_floor(0U);
    TEST_ASSERT(log.append("efgh"));
    const ExecReplayLog::Snapshot snapshot = log.snapshot();
    TEST_ASSERT_EQ((snapshot.earliest_offset), (4U));
    TEST_ASSERT_EQ((snapshot.total_bytes), (8U));
}

void test_discard_removes_only_its_capture_file() {
    const test_fs::path root = make_root("cpp-replay-discard");
    {
        std::shared_ptr<ExecReplayLog> log(
            new ExecReplayLog((root / "00000000.bin").string(), 16U)
        );
        TEST_ASSERT(log->append("temporary"));
        log->mark_discard();
    }
    TEST_ASSERT(!test_fs::exists(root / "00000000.bin"));
}

bool fits_short_paths(const std::string& root, const std::string& path) {
    std::string component;
    const auto valid = [](const std::string& name) {
        const auto dot = name.find('.');
        return !name.empty()
               && (dot == std::string::npos ? name.size() <= 8U
                                            : dot > 0U && dot <= 8U && name.size() - dot - 1U <= 3U
                                                  && name.find('.', dot + 1U) == std::string::npos);
    };
    for (std::size_t i = root.size(); i <= path.size(); ++i) {
        const char byte = i == path.size() ? '/' : path[i];
        if (byte == '/' || byte == '\\') {
            if (!component.empty() && !valid(component))
                return false;
            component.clear();
        } else {
            component.push_back(byte);
        }
    }
    return true;
}

void test_replay_root_cleans_other_instances() {
    if (test_fs::current_name_profile() == test_fs::name_profile::dos83)
        return;
    const auto root = make_root("cpp-replay-root");
    ExecReplayConfig config;
    config.dir = root.string();
    config.window_bytes = 1024U;
    config.total_bytes = 4096U;
    ExecReplayRoot unrelated(config, "../escape");
    const auto separate = unrelated.open();
    TEST_ASSERT(separate->append("other daemon"));
    TEST_ASSERT(fits_short_paths(root.string(), separate->path()));
    ExecReplayRoot distinct(config, ".._escape");
    const auto distinct_log = distinct.open();
    TEST_ASSERT_NE((distinct.daemon_dir()), (unrelated.daemon_dir()));
    TEST_ASSERT_EQ((separate->read(0U, 100U).bytes), ("other daemon"));
    const auto legacy = root / "9d2fd858-1907-477d-a284-91847613dd84";
    const auto foreign = root / "00000000-0000-4000-8000-000000000001";
    test_fs::create_directories(legacy / "inst_old" / "sess_old");
    test_fs::write_file_bytes(legacy / "inst_old" / "sess_old" / "output.log", "stale");
    test_fs::create_directories(foreign);
    std::string stale;
    {
        ExecReplayRoot replay(config, "9d2fd858-1907-477d-a284-91847613dd84");
        const auto one = replay.open();
        TEST_ASSERT(!test_fs::exists(legacy));
        TEST_ASSERT(test_fs::exists(foreign));
        const auto two = replay.open();
        TEST_ASSERT_NE((one->path()), (two->path()));
        TEST_ASSERT(fits_short_paths(root.string(), one->path()));
        TEST_ASSERT(fits_short_paths(root.string(), two->path()));
        TEST_ASSERT(one->append("released"));
        TEST_ASSERT(two->append("kept"));
        one->mark_discard();
        TEST_ASSERT(one->discard_files());
        TEST_ASSERT(!test_fs::exists(test_fs::path(one->path())));
        TEST_ASSERT_EQ((two->read(0U, 100U).bytes), ("kept"));
        stale = two->path();
    }
    test_fs::write_file_bytes(test_fs::path(stale), "left by interrupted process");
    ExecReplayRoot restarted(config, "9d2fd858-1907-477d-a284-91847613dd84");
    const auto current = restarted.open();
    TEST_ASSERT(!test_fs::exists(test_fs::path(stale)));
    TEST_ASSERT(current->append("fresh"));
    TEST_ASSERT_EQ((current->read(0U, 100U).bytes), ("fresh"));
    TEST_ASSERT_EQ((separate->read(0U, 100U).bytes), ("other daemon"));
}

#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
void test_unreadable_stale_run_does_not_block_a_new_run() {
    const auto root = make_root("cpp-replay-stale");
    ExecReplayConfig config;
    config.dir = root.string();
    const std::string daemon_id = "daemon";
    std::string old_run;
    {
        ExecReplayRoot replay(config, daemon_id);
        const auto capture = replay.open();
        old_run = path_utils::parent_directory(capture->path());
    }
    const auto orphan = test_fs::path(old_run) / "orphan";
    test_fs::write_file_bytes(orphan, "left by interrupted process");
    TEST_ASSERT(path_utils::set_path_mode(old_run, 0000U));
    ExecReplayRoot restarted(config, daemon_id);
    std::shared_ptr<ExecReplayLog> capture;
    std::exception_ptr failure;
    try {
        capture = restarted.open();
    } catch (...) {
        failure = std::current_exception();
    }
    if (test_fs::exists(test_fs::path(old_run))) {
        TEST_ASSERT(path_utils::set_path_mode(old_run, 0700U));
        TEST_ASSERT(test_fs::exists(orphan));
    }
    TEST_ASSERT(!failure);
    TEST_ASSERT(capture->append("fresh"));
    test_fs::remove_all(root);
}
#endif

void test_new_replay_never_truncates_an_existing_capture() {
    const auto root = make_root("cpp-replay-exclusive");
    const auto path = (root / "00000000.bin").string();
    ExecReplayLog retained(path, 1024U);
    TEST_ASSERT(retained.append("kept"));
    bool rejected = false;
    try {
        ExecReplayLog conflict(path, 1024U);
    } catch (const std::exception&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
    TEST_ASSERT_EQ((retained.read(0U, 100U).bytes), ("kept"));
}

void test_replay_final_owner_removes_unregistered_capture() {
    const auto root = make_root("cpp-replay-unregistered");
    const auto path = root / "00000000.bin";
    {
        ExecReplayLog log(path.string(), 1024U);
        TEST_ASSERT(log.append("failed setup"));
        TEST_ASSERT(test_fs::exists(path));
    }
    TEST_ASSERT(!test_fs::exists(path));
    const auto invalid = root / "invalid.bin";
    for (const auto window : {std::uint64_t(0U), MAX_FILE_OFFSET}) {
        bool rejected = false;
        try {
            ExecReplayLog log(invalid.string(), window);
        } catch (const std::exception&) {
            rejected = true;
        }
        TEST_ASSERT(rejected);
        TEST_ASSERT(!test_fs::exists(invalid));
    }
    ExecReplayConfig config;
    config.dir = (root / "invalid-root").string();
    config.window_bytes = MAX_FILE_OFFSET;
    ExecReplayRoot replay(config, "invalid-window");
    bool rejected = false;
    try {
        replay.open();
    } catch (const std::exception&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
    TEST_ASSERT(!test_fs::exists(test_fs::path(config.dir)));
    test_fs::remove_all(root);
}

#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
void test_transcript_root_lock_has_a_short_name_and_one_owner() {
    const auto root = make_root("cpp-transcript-lock");
    TranscriptStore::Config config;
    config.dir = root.string();
    {
        TranscriptStore store(config);
        TEST_ASSERT_EQ((test_fs::exists(root / "transcr.lck")), (file_locks_enabled()));
        bool rejected = false;
        try {
            TranscriptStore second(config);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        TEST_ASSERT_EQ((rejected), (file_locks_enabled()));
    }
    {
        TranscriptStore reopened(config);
    }
    test_fs::remove_all(root);
}

void test_transcript_logical_gaps_preserve_physical_prefix_and_terminal_status() {
    const auto root = make_root("cpp-transcript-source-gaps");
    TranscriptStore::Config config;
    config.dir = root.string();
    std::string error;
    const std::string gap_marker(
        "\n[remote-exec: output gap 3..100; 97 bytes unavailable; replay_overflow]\n"
    );
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "prefix", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "prefix", 0U, "pre", &error));
        TEST_ASSERT(store.record_gap(
            transcript_test_broker_id(),
            "prefix",
            3U,
            100U,
            TranscriptGapReason(TranscriptGapReason::Kind::ReplayOverflow),
            &error
        ));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "prefix", 100U, "END", &error));
        TEST_ASSERT(store.record_gap(
            transcript_test_broker_id(),
            "prefix",
            0U,
            100U,
            TranscriptGapReason(TranscriptGapReason::Kind::ReplayOverflow),
            &error
        ));
        std::string bytes;
        std::uint64_t from, total, earliest, file;
        TEST_ASSERT(store.read(
            transcript_test_broker_id(),
            "prefix",
            0U,
            100U,
            &bytes,
            &from,
            &total,
            &earliest,
            &error,
            &file
        ));
        TEST_ASSERT(bytes == "pre" && from == 0U && file == 0U && total == 103U);
        TEST_ASSERT(store.read(
            transcript_test_broker_id(),
            "prefix",
            3U,
            100U,
            &bytes,
            &from,
            &total,
            &earliest,
            &error,
            &file
        ));
        TEST_ASSERT(
            bytes == "END" && from == 100U && file == 3U + gap_marker.size() && total == 103U
        );
        TEST_ASSERT(
            store.seal(transcript_test_broker_id(), "prefix", test_exec::seal(103U), &error)
        );
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "tail", &opened, &error));
        TEST_ASSERT(store.record_gap(
            transcript_test_broker_id(),
            "tail",
            0U,
            100U,
            TranscriptGapReason(TranscriptGapReason::Kind::ReplayOverflow),
            &error
        ));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "tail", 100U, "END", &error));
    }
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "prefix", &opened, &error));
        TEST_ASSERT(
            opened.seal && opened.seal->captured_through == 103U && opened.received_offset == 103U
        );
        TEST_ASSERT_EQ(
            (test_fs::read_file_bytes(test_fs::path(opened.path))),
            ("pre\n[remote-exec: output gap 3..100; 97 bytes unavailable; replay_overflow]\nEND")
        );
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "tail", &opened, &error));
        TEST_ASSERT_EQ((opened.received_offset), (103U));
        TEST_ASSERT_EQ(
            (test_fs::read_file_bytes(test_fs::path(opened.path))),
            ("\n[remote-exec: output gap 0..100; 100 bytes unavailable; replay_overflow]\nEND")
        );
    }
}

void test_transcript_rotation_preserves_retained_gap_marker_mapping() {
    const auto root = make_root("cpp-transcript-rotation-gap-marker");
    TranscriptStore::Config config;
    config.dir = root.string();
    config.per_session_bytes = 128U;
    std::string error;
    const std::string expected_marker(
        "\n[remote-exec: output gap 80..100; 20 bytes unavailable; sink_outage]\n"
    );
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(
            store.create_session(transcript_test_broker_id(), "rotate-gap", &opened, &error)
        );
        TEST_ASSERT(store.append(
            transcript_test_broker_id(),
            "rotate-gap",
            0U,
            std::string(80U, 'p'),
            &error
        ));
        TEST_ASSERT(store.record_gap(
            transcript_test_broker_id(),
            "rotate-gap",
            80U,
            100U,
            TranscriptGapReason(TranscriptGapReason::Kind::SinkOutage),
            &error
        ));
        TEST_ASSERT(store.append(
            transcript_test_broker_id(),
            "rotate-gap",
            100U,
            std::string(60U, 't'),
            &error
        ));
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "rotate-gap", &opened, &error));
        TEST_ASSERT_EQ((opened.gaps.size()), (1U));
        TEST_ASSERT_EQ((opened.gaps[0].marker_bytes), (expected_marker.size()));

        std::string bytes;
        std::uint64_t from, total, earliest, file;
        TEST_ASSERT(store.read(
            transcript_test_broker_id(),
            "rotate-gap",
            100U,
            60U,
            &bytes,
            &from,
            &total,
            &earliest,
            &error,
            &file
        ));
        TEST_ASSERT(bytes == std::string(60U, 't') && from == 100U);
        TEST_ASSERT_EQ((file), (opened.gaps[0].marker_bytes + (80U - opened.earliest_offset)));
    }
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "rotate-gap", &opened, &error));
        TEST_ASSERT_EQ((opened.gaps.size()), (1U));
        TEST_ASSERT_EQ((opened.gaps[0].marker_bytes), (expected_marker.size()));
        std::string bytes;
        std::uint64_t from, total, earliest, file;
        TEST_ASSERT(store.read(
            transcript_test_broker_id(),
            "rotate-gap",
            100U,
            60U,
            &bytes,
            &from,
            &total,
            &earliest,
            &error,
            &file
        ));
        TEST_ASSERT(bytes == std::string(60U, 't') && from == 100U);
        TEST_ASSERT_EQ((file), (opened.gaps[0].marker_bytes + (80U - opened.earliest_offset)));
    }
    test_fs::remove_all(root);
}

void test_transcript_old_gap_payload_is_isolated_without_rewriting_it() {
    const auto root = make_root("cpp-transcript-old-gap-reject");
    TranscriptStore::Config config;
    config.dir = root.string();
    std::string error;
    std::string path;
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(
            store.create_session(transcript_test_broker_id(), "legacy-gap", &opened, &error)
        );
        path = opened.path;
        TEST_ASSERT(store.append(transcript_test_broker_id(), "legacy-gap", 0U, "pre", &error));
        TEST_ASSERT(store.record_gap(
            transcript_test_broker_id(),
            "legacy-gap",
            3U,
            6U,
            TranscriptGapReason(TranscriptGapReason::Kind::ReplayOverflow),
            &error
        ));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "legacy-gap", 6U, "end", &error));
    }

    const auto metadata_path = test_fs::path::physical(path.substr(0U, path.size() - 4U) + ".tlv");
    auto fields = read_disk_record(metadata_path);
    fields.remove(disk_layout::Root::GAP_MARKERS);
    std::vector<std::vector<std::uint8_t>> gaps;
    TEST_ASSERT(fields.get(disk_layout::Root::GAPS, &gaps, &error) && gaps.size() == 1U);
    remote_exec::id_tlv::store::Record gap;
    TEST_ASSERT(gap.read(remote_exec::id_tlv::View{gaps[0].data(), gaps[0].size()}, &error));
    gap.remove(disk_layout::Gap::MARKER_BYTES);
    gaps[0] = gap.bytes();
    fields.set_raw(disk_layout::Root::GAPS, remote_exec::id_tlv::encode(gaps, 0U));
    const auto old_payload = std::string("preend");
    test_fs::write_file_bytes(path, old_payload);
    test_fs::write_file_bytes(
        metadata_path,
        remote_exec::id_tlv::store::encode_file(
            disk_layout::MAGIC,
            disk_layout::MAJOR,
            1U,
            fields.bytes()
        )
    );

    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(
            !store.open_session(transcript_test_broker_id(), "legacy-gap", &opened, &error)
        );
        TEST_ASSERT(!error.empty());
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "healthy", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "healthy", 0U, "available", &error));
    }
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "healthy", &opened, &error));
    }
    TEST_ASSERT_EQ((test_fs::read_file_bytes(test_fs::path::physical(path))), (old_payload));
}

void test_transcript_rewrite_keeps_known_fields() {
    const auto root = make_root("cpp-transcript-future-minor");
    TranscriptStore::Config config;
    config.dir = root.string();
    std::string error;
    const auto seal = test_exec::seal(11U);
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "future", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "future", 0U, "pre", &error));
        TEST_ASSERT(store.record_gap(
            transcript_test_broker_id(),
            "future",
            3U,
            8U,
            TranscriptGapReason(TranscriptGapReason::Kind::SinkOutage),
            &error
        ));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "future", 8U, "END", &error));
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "future", seal, &error));
    }
    const auto path = transcript_owner_directory(root, transcript_test_broker_id()) / "future.tlv";
    auto fields = read_disk_record(path);
    const std::vector<std::uint8_t> future{0U, 255U, 128U, 7U};
    fields.set_raw(901U, future);
    std::vector<std::uint8_t> seal_bytes;
    TEST_ASSERT(fields.get(disk_layout::Root::SEAL, &seal_bytes, &error));
    remote_exec::id_tlv::store::Record saved_seal;
    TEST_ASSERT(
        saved_seal.read(remote_exec::id_tlv::View{seal_bytes.data(), seal_bytes.size()}, &error)
    );
    saved_seal.set_raw(902U, future);
    seal_bytes = saved_seal.bytes();
    fields.set_raw(disk_layout::Root::SEAL, seal_bytes);
    std::vector<std::vector<std::uint8_t>> gaps;
    TEST_ASSERT(fields.get(disk_layout::Root::GAPS, &gaps, &error) && gaps.size() == 1U);
    remote_exec::id_tlv::store::Record gap;
    TEST_ASSERT(gap.read(remote_exec::id_tlv::View{gaps[0].data(), gaps[0].size()}, &error));
    gap.set_raw(903U, future);
    gaps[0] = gap.bytes();
    fields.set_raw(disk_layout::Root::GAPS, remote_exec::id_tlv::encode(gaps, 0U));
    test_fs::write_file_bytes(
        path,
        remote_exec::id_tlv::store::encode_file(
            disk_layout::MAGIC,
            disk_layout::MAJOR,
            9U,
            fields.bytes()
        )
    );
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "future", &opened, &error));
        TEST_ASSERT(
            opened.seal
            && remote_exec::id_tlv::encode(*opened.seal, 0U)
                   == remote_exec::id_tlv::encode(seal, 0U)
        );
        TEST_ASSERT_EQ(
            (test_fs::read_file_bytes(test_fs::path(opened.path))),
            ("pre\n[remote-exec: output gap 3..8; 5 bytes unavailable; sink_outage]\nEND")
        );
    }
    {
        TranscriptStore store(config);
        std::uint64_t freed = 0U;
        TEST_ASSERT(
            store.rotate_for_quota(transcript_test_broker_id(), "future", 1U, &freed, &error)
        );
        TEST_ASSERT_EQ((freed), (1U));
    }
    std::uint16_t minor;
    fields = read_disk_record(path, &minor);
    TEST_ASSERT_EQ((minor), (disk_layout::CURRENT_MINOR));
    TEST_ASSERT(!fields.has(901U));
    std::vector<std::uint8_t> saved;
    TEST_ASSERT(fields.get(disk_layout::Root::SEAL, &saved, &error));
    TEST_ASSERT_EQ((saved), (remote_exec::id_tlv::encode(seal, 0U)));
    TEST_ASSERT(fields.get(disk_layout::Root::GAPS, &gaps, &error) && gaps.size() == 1U);
    TEST_ASSERT(gap.read(remote_exec::id_tlv::View{gaps[0].data(), gaps[0].size()}, &error));
    TEST_ASSERT(!gap.has(903U));
}

void test_transcript_unknown_major_and_metadata_filename_errors_are_isolated() {
    const auto root = make_root("cpp-transcript-unsupported-metadata");
    TranscriptStore::Config config;
    config.dir = root.string();
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        std::string error;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "major", &opened, &error));
    }
    const auto owner = transcript_owner_directory(root, transcript_test_broker_id());
    const auto path = owner / "major.tlv";
    auto bytes = test_fs::read_file_bytes(path);
    bytes[8] = 2;
    test_fs::write_file_bytes(path, bytes);
    TranscriptOpenResult opened;
    std::string error;
    {
        TranscriptStore store(config);
        TEST_ASSERT(!store.open_session(transcript_test_broker_id(), "major", &opened, &error));
        TEST_ASSERT(!error.empty());
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "healthy", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "healthy", 0U, "available", &error));
        TEST_ASSERT(test_fs::read_file_bytes(path) == bytes);
    }
    {
        TranscriptStore store(config);
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "healthy", &opened, &error));
        TEST_ASSERT(!store.open_session(transcript_test_broker_id(), "major", &opened, &error));
    }
    test_fs::remove_all(path);
    bytes[8] = 1U;
    test_fs::write_file_bytes(owner / "session-old.tlv", bytes);
    {
        TranscriptStore store(config);
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "healthy", &opened, &error));
        TEST_ASSERT(
            !store.open_session(transcript_test_broker_id(), "session-old", &opened, &error)
        );
        TEST_ASSERT_NE((error.find("metadata ID does not match")), (std::string::npos));
    }
    test_fs::remove_all(owner / "session-old.tlv");
    test_fs::remove_all(owner / "major.log");
    const auto legacy_json = owner / "session-old.json";
    test_fs::write_file_bytes(legacy_json, "{}");
    TranscriptStore store(config);
    TEST_ASSERT(test_fs::exists(legacy_json));
}

void test_transcript_control_characters_survive_metadata_reopen() {
    const auto root = make_root("cpp-transcript-tlv-controls");
    TranscriptStore::Config config;
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    // POSIX permits control bytes in directory names; the path remains native.
    config.dir = (root / "output-\a\f").string();
#else
    config.dir = root.string();
#endif
    const std::string id = "source";
    const std::string reason = "missing\b\f\x01";
    const auto seal = test_exec::seal(11U, 7);
    std::string path;
    std::string error;
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), id, &opened, &error));
        path = opened.path;
        TEST_ASSERT(store.append(transcript_test_broker_id(), id, 0U, "pre", &error));
        TEST_ASSERT(store.record_gap(
            transcript_test_broker_id(),
            id,
            3U,
            8U,
            TranscriptGapReason::from_storage(reason),
            &error
        ));
        TEST_ASSERT(store.append(transcript_test_broker_id(), id, 8U, "END", &error));
        TEST_ASSERT(store.seal(transcript_test_broker_id(), id, seal, &error));
    }
    disk_layout::Root metadata;
    std::uint16_t minor;
    TEST_ASSERT(
        disk_layout::Root::decode_file(
            test_fs::read_file_bytes(test_fs::path(path.substr(0U, path.size() - 4U) + ".tlv")),
            &minor,
            &metadata,
            &error
        )
    );
    TEST_ASSERT_EQ((metadata.id), (id));
    TEST_ASSERT(metadata.gaps.size() == 1U && metadata.gaps[0].reason == reason);
    {
        TranscriptStore store(config);
        TranscriptOpenResult opened;
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), id, &opened, &error));
        TEST_ASSERT(opened.path == path && opened.received_offset == 11U);
        TEST_ASSERT(
            opened.seal
            && remote_exec::id_tlv::encode(*opened.seal, 0U)
                   == remote_exec::id_tlv::encode(seal, 0U)
        );
        TEST_ASSERT_EQ(
            (test_fs::read_file_bytes(test_fs::path(path))),
            ("pre\n[remote-exec: output gap 3..8; 5 bytes unavailable; missing%08%0C%01]\nEND")
        );
        std::string bytes;
        std::uint64_t from, total, earliest;
        TEST_ASSERT(store.read(
            transcript_test_broker_id(),
            id,
            3U,
            64U,
            &bytes,
            &from,
            &total,
            &earliest,
            &error
        ));
        TEST_ASSERT(bytes == "END" && from == 8U && total == 11U);
    }
}

void test_transcript_invalid_utf8_does_not_publish_a_seal() {
    const auto root = make_root("cpp-transcript-invalid-utf8");
    TranscriptStore::Config config;
    config.dir = root.string();
    TranscriptOpenResult opened;
    std::string error;
    const auto valid = test_exec::seal(0U);
    {
        TranscriptStore store(config);
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "source", &opened, &error));
        auto invalid = test_exec::seal(0U);
        remote_exec::wire::ExecSourceLost lost;
        lost.error.has = true;
        lost.error.value.kind = "internal";
        lost.error.value.code = "internal_error";
        lost.error.value.message = "invalid UTF-8: \xff";
        invalid.completion = remote_exec::wire::BrokerCompletion::source_lost(lost);
        TEST_ASSERT(!store.seal(transcript_test_broker_id(), "source", invalid, &error));
        TEST_ASSERT_NE((error.find("encode transcript metadata")), (std::string::npos));
        TEST_ASSERT_NE((error.find("UTF-8")), (std::string::npos));
        TEST_ASSERT_NE((error.find("source.tlv")), (std::string::npos));
        TEST_ASSERT(store.open_session(transcript_test_broker_id(), "source", &opened, &error));
        TEST_ASSERT(!opened.seal);
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "source", valid, &error));
    }
    TranscriptStore reopened(config);
    TEST_ASSERT(reopened.open_session(transcript_test_broker_id(), "source", &opened, &error));
    TEST_ASSERT(
        opened.seal
        && remote_exec::id_tlv::encode(*opened.seal, 0U) == remote_exec::id_tlv::encode(valid, 0U)
    );
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    config.dir = (root / "invalid-\xff").string();
    TranscriptStore invalid_path(config);
    // Native directory bytes do not belong in UTF-8 metadata: the path is derived.
    TEST_ASSERT(
        invalid_path.create_session(transcript_test_broker_id(), "source", &opened, &error)
    );
    TEST_ASSERT(
        test_fs::exists(
            transcript_owner_directory(
                test_fs::path::physical(config.dir),
                transcript_test_broker_id()
            )
            / "source.tlv"
        )
    );
#endif
}

#endif

void test_replay_changes_notify_only_on_real_progress() {
    const auto root = make_root("cpp-replay-notifications");
    ExecReplayLog log((root / "00000000.bin").string(), 1024U);
    unsigned changed = 0U;
    const auto subscription = log.subscribe([&changed]() { ++changed; });
    TEST_ASSERT(log.version() == 0U && changed == 0U);
    TEST_ASSERT(log.append("data"));
    TEST_ASSERT_EQ((changed), (1U));
    TEST_ASSERT(log.finish_capture());
    log.publish_terminal(test_exec::terminal(4U));
    TEST_ASSERT_EQ((changed), (2U));
    log.unsubscribe(subscription);
    log.mark_discard();
    TEST_ASSERT_EQ((changed), (2U));
}

void test_discard_requires_actual_file_removal_and_can_retry() {
    const auto root = make_root("cpp-replay-cleanup-retry");
    const auto source = root / "source.bin";
    const auto destination = root / "blocked.bin";
    // Model a directory entry replaced by a nonempty directory. Adopt the
    // actual opened backend so this failure works on Windows as well as POSIX.
    test_fs::create_directories(destination);
    test_fs::write_file_bytes(destination / "blocker", "keep");
    TEST_ASSERT(!path_utils::remove_path(destination.string()));
    TEST_ASSERT_NE((errno), (ENOENT));
    ExecReplayLog log(
        destination.string(),
        1024U,
        ScopedFile(path_utils::open_file_exclusive(source.string()))
    );
    TEST_ASSERT(log.append("data"));
    TEST_ASSERT(log.finish_capture());
    log.publish_terminal(test_exec::terminal(4U));
    log.mark_discard();
    TEST_ASSERT(!log.discard_files());
    TEST_ASSERT(test_fs::exists(destination / "blocker"));
    test_fs::remove_all(destination);
    TEST_ASSERT(path_utils::rename_path(source.string(), destination.string()));
    TEST_ASSERT(log.discard_files());
    TEST_ASSERT(!test_fs::exists(destination));
    TEST_ASSERT(log.discard_files());
}

#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
void test_transcript_cleanup_tries_all_paths_and_retains_failed_entry() {
    const auto root = make_root("cpp-transcript-cleanup-errors");
    TranscriptStore::Config config;
    config.dir = root.string();
    config.max_entries = 1U;
    config.ttl_seconds = 0U;
    TranscriptStore store(config);
    TranscriptOpenResult opened;
    std::string error;
    TEST_ASSERT(store.create_session(transcript_test_broker_id(), "one", &opened, &error));
    TEST_ASSERT(store.append(transcript_test_broker_id(), "one", 0U, "old", &error));
    TEST_ASSERT(store.seal(transcript_test_broker_id(), "one", test_exec::seal(3U), &error));
    const auto payload = test_fs::path(opened.path);
    const auto owner = transcript_owner_directory(root, transcript_test_broker_id());
    const auto metadata = owner / "one.tlv";
    test_fs::remove_all(payload);
    test_fs::create_directories(payload);
    test_fs::write_file_bytes(payload / "blocker", "keep");
    test_fs::write_file_bytes(owner / "one.log.tmp", "old temporary payload");
    test_fs::write_file_bytes(owner / "one.tlv.tmp", "old temporary metadata");
    // The failed old archive is unrelated to this successful new operation.
    TEST_ASSERT(store.create_session(transcript_test_broker_id(), "two", &opened, &error));
    TEST_ASSERT(test_fs::exists(payload));
    TEST_ASSERT(!test_fs::exists(metadata));
    TEST_ASSERT(!test_fs::exists(owner / "one.log.tmp"));
    TEST_ASSERT(!test_fs::exists(owner / "one.tlv.tmp"));
    TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (3U));
    TEST_ASSERT(!store.maintain(&error));
    TEST_ASSERT_NE((error.find("remove retained transcript")), (std::string::npos));
    TEST_ASSERT_NE((error.find("one.log")), (std::string::npos));
    TEST_ASSERT_NE((error.find("errno")), (std::string::npos));
    TEST_ASSERT(store.open_session(transcript_test_broker_id(), "two", &opened, &error));
    test_fs::remove_all(payload);
    TEST_ASSERT(store.maintain(&error));
    TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (0U));
    TEST_ASSERT(store.open_session(transcript_test_broker_id(), "two", &opened, &error));
}

void test_owner_maintenance_failure_preserves_completed_archive_results() {
    const auto root = make_root("cpp-transcript-owner-cleanup-result");
    TranscriptStore::Config config;
    config.dir = root.string();
    config.per_session_bytes = 64U;
    config.max_transcript_bytes_per_broker = 4U;
    config.ttl_seconds = 0U;
    TranscriptStore store(config);
    TranscriptOpenResult opened;
    std::string error;
    TEST_ASSERT(store.create_session(transcript_test_broker_id(), "old", &opened, &error));
    TEST_ASSERT(store.append(transcript_test_broker_id(), "old", 0U, "old!", &error));
    TEST_ASSERT(store.seal(transcript_test_broker_id(), "old", test_exec::seal(4U), &error));
    const auto owner = transcript_owner_directory(root, transcript_test_broker_id());
    const auto old = owner / "old.log";
    test_fs::remove_all(old);
    test_fs::create_directories(old);
    test_fs::write_file_bytes(old / "blocker", "cannot remove old archive");
    // This append crosses the owner waterline only after its own bytes have
    // been accepted. Failing old-history cleanup cannot turn it into an error.
    TEST_ASSERT(store.create_session(transcript_test_broker_id(), "live", &opened, &error));
    error.clear();
    TEST_ASSERT(store.append(transcript_test_broker_id(), "live", 0U, "x", &error));
    TEST_ASSERT(error.empty());
    TEST_ASSERT_EQ((store.retained_bytes_for_broker(transcript_test_broker_id())), (4U));
    TEST_ASSERT(test_fs::exists(old / "blocker"));
    // Maintenance may trim the live prefix. The source cursor and the read
    // result remain valid and its own error must not become a cleanup error.
    TEST_ASSERT(store.open_session(transcript_test_broker_id(), "live", &opened, &error));
    TEST_ASSERT_EQ((opened.total_bytes), (1U));
    std::string bytes;
    TEST_ASSERT(store.read(
        transcript_test_broker_id(),
        "live",
        0U,
        32U,
        &bytes,
        nullptr,
        nullptr,
        nullptr,
        &error
    ));
    error.clear();
    TEST_ASSERT(!store.append(transcript_test_broker_id(), "live", 8U, "bad", &error));
    TEST_ASSERT_EQ((error), ("transcript append starts past the current end"));
    TEST_ASSERT(store.seal(transcript_test_broker_id(), "live", test_exec::seal(1U), &error));
    // The blocked archive remains accounted and can be reclaimed later.
    test_fs::remove_all(old);
    TEST_ASSERT(store.create_session(transcript_test_broker_id(), "next", &opened, &error));
    TEST_ASSERT(store.append(transcript_test_broker_id(), "next", 0U, "next", &error));
    TEST_ASSERT(store.maintain(&error));
    TEST_ASSERT(store.retained_bytes_for_broker(transcript_test_broker_id()) <= 4U);
}

void test_rotation_temporary_failure_keeps_original_archive_retryable() {
    const auto root = make_root("cpp-transcript-rewrite-retry");
    TranscriptStore::Config config;
    config.dir = root.string();
    config.ttl_seconds = 0U;
    TranscriptStore store(config);
    TranscriptOpenResult opened;
    std::string error;
    TEST_ASSERT(store.create_session(transcript_test_broker_id(), "live", &opened, &error));
    TEST_ASSERT(store.append(transcript_test_broker_id(), "live", 0U, "abcdef", &error));
    const auto path = test_fs::path(opened.path);
    const auto temporary = test_fs::path(opened.path + ".tmp");
    test_fs::create_directories(temporary);
    test_fs::write_file_bytes(temporary / "blocker", "cannot open temporary output");
    std::uint64_t freed = 0U;
    TEST_ASSERT(!store.rotate_for_quota(transcript_test_broker_id(), "live", 2U, &freed, &error));
    TEST_ASSERT_NE((error.find("rotation destination")), (std::string::npos));
    TEST_ASSERT_EQ((freed), (0U));
    TEST_ASSERT_EQ((test_fs::read_file_bytes(path)), ("abcdef"));
    TEST_ASSERT(store.open_session(transcript_test_broker_id(), "live", &opened, &error));
    TEST_ASSERT(opened.earliest_offset == 0U && opened.total_bytes == 6U);
    test_fs::remove_all(temporary);
    TEST_ASSERT(store.append(transcript_test_broker_id(), "live", 6U, "gh", &error));
    TEST_ASSERT(store.rotate_for_quota(transcript_test_broker_id(), "live", 2U, &freed, &error));
    TEST_ASSERT_EQ((freed), (2U));
    TEST_ASSERT_EQ((test_fs::read_file_bytes(path)), ("cdefgh"));
    TEST_ASSERT(store.seal(transcript_test_broker_id(), "live", test_exec::seal(8U), &error));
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
    TEST_ASSERT_EQ((entered_ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT_EQ((ready.wait_for(std::chrono::milliseconds(0))), (std::future_status::timeout));
    // Capture completion and cancellation can race for the same producer.
    std::thread capture([acceptance]() { acceptance->accept(); });
    acceptance->accept();
    capture.join();
    TEST_ASSERT_EQ((ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    reader.join();
    acceptance->accept(); // A later retirement/shutdown wake is harmless.
    acceptance->wait();
}

void test_seal_preserves_typed_failure_and_rejects_conflicts() {
    const auto root = make_root("cpp-transcript-seal");
    TranscriptStore::Config config;
    config.dir = root.string();
    TranscriptOpenResult opened;
    std::string error;
    auto seal = test_exec::seal(10U);
    {
        TranscriptStore store(config);
        TEST_ASSERT(store.create_session(transcript_test_broker_id(), "source", &opened, &error));
        TEST_ASSERT(store.append(transcript_test_broker_id(), "source", 0U, "pre", &error));
        seal.captured_through = 3U;
        TEST_ASSERT(
            !store.seal(transcript_test_broker_id(), "source", seal, &error)
        ); // A normal exit requires all output.
        remote_exec::wire::CaptureFailure failure;
        failure.error.kind = "internal";
        failure.error.code = "internal_error";
        failure.error.message = "capture write failed";
        auto terminal = test_exec::terminal(10U);
        terminal.outcome = remote_exec::wire::SourceOutcome::capture_failed(failure);
        seal.completion = remote_exec::wire::BrokerCompletion::captured(terminal);
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "source", seal, &error));
        TEST_ASSERT(store.seal(transcript_test_broker_id(), "source", seal, &error));
        auto conflict = seal;
        conflict.completion =
            remote_exec::wire::BrokerCompletion::source_lost(remote_exec::wire::ExecSourceLost());
        TEST_ASSERT(!store.seal(transcript_test_broker_id(), "source", conflict, &error));
        TEST_ASSERT(!store.append(transcript_test_broker_id(), "source", 3U, "late", &error));
        TEST_ASSERT(!store.record_gap(
            transcript_test_broker_id(),
            "source",
            3U,
            10U,
            TranscriptGapReason(TranscriptGapReason::Kind::ReplayOverflow),
            &error
        ));
    }
    TranscriptStore reopened(config);
    TEST_ASSERT(reopened.open_session(transcript_test_broker_id(), "source", &opened, &error));
    TEST_ASSERT(
        opened.seal
        && remote_exec::id_tlv::encode(*opened.seal, 0U) == remote_exec::id_tlv::encode(seal, 0U)
    );
    // Failure to persist never publishes a seal or acknowledges it as saved.
    TEST_ASSERT(reopened.create_session(transcript_test_broker_id(), "blocked", &opened, &error));
    const auto temporary =
        transcript_owner_directory(root, transcript_test_broker_id()) / "blocked.tlv.tmp";
    test_fs::create_directories(temporary);
    test_fs::write_file_bytes(temporary / "blocker", "keep");
    TEST_ASSERT(
        !reopened.seal(transcript_test_broker_id(), "blocked", test_exec::seal(0U), &error)
    );
    TEST_ASSERT_NE((error.find("open transcript metadata")), (std::string::npos));
    TEST_ASSERT_NE((error.find("blocked.tlv.tmp")), (std::string::npos));
    TEST_ASSERT_NE((error.find("errno")), (std::string::npos));
    // Reopening retries an incomplete checkpoint, so the real I/O failure
    // must stay visible until its cause is removed.
    TEST_ASSERT(!reopened.open_session(transcript_test_broker_id(), "blocked", &opened, &error));
    test_fs::remove_all(temporary);
    TEST_ASSERT(reopened.open_session(transcript_test_broker_id(), "blocked", &opened, &error));
    TEST_ASSERT(!opened.seal);
    TEST_ASSERT(reopened.seal(transcript_test_broker_id(), "blocked", test_exec::seal(0U), &error));
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    if (test_fs::exists(test_fs::path("/dev/full"))) {
        TEST_ASSERT(
            reopened.create_session(transcript_test_broker_id(), "close-failure", &opened, &error)
        );
        const auto temporary =
            transcript_owner_directory(root, transcript_test_broker_id()) / "close-failure.tlv.tmp";
        test_fs::create_symlink(test_fs::path("/dev/full"), temporary);
        TEST_ASSERT(
            !reopened
                 .seal(transcript_test_broker_id(), "close-failure", test_exec::seal(0U), &error)
        );
        TEST_ASSERT_NE((error.find("fclose transcript metadata")), (std::string::npos));
        TEST_ASSERT_NE((error.find("close-failure.tlv.tmp")), (std::string::npos));
        TEST_ASSERT_NE((error.find("errno")), (std::string::npos));
        test_fs::remove_all(temporary);
        TEST_ASSERT(
            reopened.open_session(transcript_test_broker_id(), "close-failure", &opened, &error)
        );
        TEST_ASSERT(!opened.seal);
        TEST_ASSERT(
            reopened.seal(transcript_test_broker_id(), "close-failure", test_exec::seal(0U), &error)
        );
    }
#endif
}

#endif

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
void test_failed_replay_write_does_not_publish_or_read_invalid_output() {
    if (!test_fs::exists(test_fs::path("/dev/full")))
        return;
    const auto root = make_root("cpp-replay-write-failure");
    const auto path = root / "00000000.bin";
    test_fs::create_symlink(test_fs::path("/dev/full"), path);
    ExecReplayLog log(path.string(), 8U, ScopedFile(path_utils::open_file(path.string(), "w+b")));
    std::string failure;
    try {
        (void)log.append("unwritten");
    } catch (...) {
        failure = exception_message(std::current_exception());
    }
    TEST_ASSERT_NE((failure.find("00000000.bin")), (std::string::npos));
    TEST_ASSERT(
        failure.find("fwrite") != std::string::npos || failure.find("fflush") != std::string::npos
    );
    TEST_ASSERT_EQ((log.total_bytes()), (0U));
    TEST_ASSERT(log.read(0U, 100U).bytes.empty());
    bool closed_failure = false;
    try {
        (void)log.append("later");
    } catch (const std::exception&) {
        closed_failure = true;
    }
    TEST_ASSERT(closed_failure);
    log.mark_discard();
    TEST_ASSERT(log.discard_files());
}

void test_replay_read_failure_is_not_empty_output() {
    const auto root = make_root("cpp-replay-read-failure");
    const auto path = root / "00000000.bin";
    ExecReplayLog log(path.string(), 1024U);
    TEST_ASSERT(log.append("captured bytes"));
    log.publish_terminal(test_exec::terminal(14U));
    // Truncation after capture must not look like a source with no new bytes.
    test_fs::write_file_bytes(path, "");
    std::string failure;
    try {
        (void)log.read(0U, 100U);
    } catch (...) {
        failure = exception_message(std::current_exception());
    }
    TEST_ASSERT_NE((failure.find("EOF")), (std::string::npos));
    TEST_ASSERT_NE((failure.find("00000000.bin")), (std::string::npos));
    TEST_ASSERT_NE((failure.find("offset 0")), (std::string::npos));
    TEST_ASSERT_EQ((log.total_bytes()), (14U));
    TEST_ASSERT(log.terminal() && log.terminal()->final_offset == 14U);
    TEST_ASSERT(log.read(14U, 100U).bytes.empty()); // Genuine end remains empty.
}

void test_source_io_delivers_failures_and_continues_serial_work() {
    EventLoop loop;
    TEST_ASSERT(loop.valid());
    BlockingPool pool(1U, 4U);
    const auto output = std::make_shared<ExecReplayLog>(1024U);
    output->configure_io(&loop, &pool);
    std::atomic<unsigned> completions(0U);
    std::thread owner([&loop]() { loop.run(); });
    const auto owner_id = owner.get_id();
    output->enqueue_io(
        []() {
            try {
                throw std::runtime_error("read failed at native boundary");
            } catch (...) {
                std::throw_with_nested(std::runtime_error("capture append"));
            }
        },
        [owner_id, &completions](std::exception_ptr failure) {
            TEST_ASSERT_EQ((std::this_thread::get_id()), (owner_id));
            const auto message = exception_message(failure);
            TEST_ASSERT_NE((message.find("capture append")), (std::string::npos));
            TEST_ASSERT_NE((message.find("native boundary")), (std::string::npos));
            TEST_ASSERT_EQ((++completions), (1U));
        }
    );
    output->enqueue_io(
        []() { throw 17; },
        [owner_id, &completions](std::exception_ptr failure) {
            TEST_ASSERT_EQ((std::this_thread::get_id()), (owner_id));
            TEST_ASSERT_NE((exception_message(failure).find("non-standard")), (std::string::npos));
            TEST_ASSERT_EQ((++completions), (2U));
        }
    );
    std::promise<void> done;
    auto ready = done.get_future();
    output->enqueue_io(
        [output]() { TEST_ASSERT(output->append("after failure")); },
        [&completions, &done](std::exception_ptr failure) {
            TEST_ASSERT(!failure);
            TEST_ASSERT_EQ((++completions), (3U));
            done.set_value();
        }
    );
    TEST_ASSERT_EQ((ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT_EQ((output->read(0U, 100U).bytes), ("after failure"));
    loop.stop();
    owner.join();
    TEST_ASSERT_EQ((completions.load()), (3U));
}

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
    TEST_ASSERT_EQ((entered_ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT(pool.post([]() {})); // Fill the worker queue as well.
    const auto output = std::make_shared<ExecReplayLog>((root / "00000000.bin").string(), 1024U);
    output->configure_io(&loop, &pool);
    std::atomic<unsigned> completed(0U);
    std::thread owner([&loop]() { loop.run(); });
    output->enqueue_io(
        [output, &completed]() {
            TEST_ASSERT(output->append("first"));
            TEST_ASSERT_EQ((++completed), (1U));
        },
        [](std::exception_ptr failure) { TEST_ASSERT(!failure); }
    );
    output->enqueue_io(
        [output, &completed]() {
            TEST_ASSERT_EQ((output->read(0U, 100U).bytes), ("first"));
            TEST_ASSERT(output->append("second"));
            TEST_ASSERT_EQ((++completed), (2U));
        },
        [](std::exception_ptr failure) { TEST_ASSERT(!failure); }
    );
    const auto done = std::make_shared<std::promise<void>>();
    auto ready = done->get_future();
    output->enqueue_io(
        [output, &completed]() {
            TEST_ASSERT(output->finish_capture());
            TEST_ASSERT(!output->terminal());
            TEST_ASSERT_EQ((++completed), (3U));
        },
        [output, done](std::exception_ptr failure) {
            TEST_ASSERT(!failure);
            output->publish_terminal(test_exec::terminal(11U));
            done->set_value();
        }
    );
    TEST_ASSERT_EQ((completed.load()), (0U));
    TEST_ASSERT(!output->terminal());
    release->set_value();
    TEST_ASSERT_EQ((ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT(output->terminal() && output->terminal()->final_offset == 11U);
    TEST_ASSERT_EQ((output->read(0U, 100U).bytes), ("firstsecond"));
    // Merely leaving a terminal source idle does not enqueue more disk work.
    const auto drained = std::make_shared<std::promise<void>>();
    auto drained_ready = drained->get_future();
    loop.post([&loop, drained]() { loop.post([drained]() { drained->set_value(); }); });
    TEST_ASSERT_EQ((drained_ready.wait_for(std::chrono::seconds(3))), (std::future_status::ready));
    TEST_ASSERT_EQ((completed.load()), (3U));
    loop.stop();
    owner.join();
}
#endif

} // namespace

int main() {
    TEST_SUITE("exec-replay-log");
#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
    if (test_fs::transcript_store_supported()) {
        test_bulk_transcript_append_preserves_overlap_and_offsets();
        test_capture_acceptance_wakes_without_polling_and_completes_once();
        test_seal_preserves_typed_failure_and_rejects_conflicts();
        test_transcript_cleanup_tries_all_paths_and_retains_failed_entry();
        test_owner_maintenance_failure_preserves_completed_archive_results();
        test_rotation_temporary_failure_keeps_original_archive_retryable();
    }
#endif
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    test_source_io_waits_for_pool_capacity_and_serializes_work();
    test_source_io_delivers_failures_and_continues_serial_work();
    test_replay_read_failure_is_not_empty_output();
    test_failed_replay_write_does_not_publish_or_read_invalid_output();
#endif
    test_discard_requires_actual_file_removal_and_can_retry();
#if defined(REMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK)                                                   \
    && !defined(REMOTE_EXEC_CPP_TEST_EXCLUDE_TRANSCRIPT_STORE)
    if (test_fs::transcript_store_supported()) {
        test_transcript_root_lock_has_a_short_name_and_one_owner();
        test_transcript_logical_gaps_preserve_physical_prefix_and_terminal_status();
        test_transcript_rotation_preserves_retained_gap_marker_mapping();
        test_transcript_old_gap_payload_is_isolated_without_rewriting_it();
        test_transcript_rewrite_keeps_known_fields();
        test_transcript_unknown_major_and_metadata_filename_errors_are_isolated();
        test_transcript_control_characters_survive_metadata_reopen();
        test_transcript_invalid_utf8_does_not_publish_a_seal();
    }
#endif
    test_replay_changes_notify_only_on_real_progress();
    test_window_trims_and_reads_absolute_offsets();
    test_ack_trim_moves_the_earliest_offset();
    test_circular_replay_wraps_utf8_and_acknowledges_without_rewriting();
    test_large_appends_keep_a_small_private_file();
    TEST_RUN(test_live_file_append_preserves_replay_and_utf8_boundaries());
    TEST_RUN(test_live_file_cache_survives_reads_before_latest_append());
    test_memory_replay_is_bounded_and_notified_without_creating_a_file();
    test_memory_replay_root_does_not_create_its_configured_directory();
    test_tiny_replay_windows_keep_complete_unicode_characters();
    test_utf8_trim_never_splits_a_character();
    test_replay_chunk_boundaries_preserve_unicode();
    test_bulk_stdio_write_preserves_binary_bytes_and_reports_failure();
    test_large_replay_write_crosses_ring_and_utf8_boundaries();
    test_finish_publishes_terminal_without_a_disk_shadow();
    test_finish_records_a_signal();
    test_retention_floor_blocks_ack_trim();
    test_retention_floor_does_not_block_overflow();
    test_discard_removes_only_its_capture_file();
    test_replay_root_cleans_other_instances();
#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    TEST_RUN(test_unreadable_stale_run_does_not_block_a_new_run());
#endif
    test_new_replay_never_truncates_an_existing_capture();
    test_replay_final_owner_removes_unregistered_capture();
    return 0;
}
