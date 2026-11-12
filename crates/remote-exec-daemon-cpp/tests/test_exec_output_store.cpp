#include "test_assert.h"

#include <cstddef>
#include <string>

#include "exec/exec_output_store.h"

namespace {

void test_window_trims_and_reads_absolute_offsets() {
    ExecOutputStore store(8U);
    store.append("abcdefgh");
    store.append("ijkl");
    const ExecOutputStore::Snapshot snapshot = store.snapshot();
    TEST_ASSERT(snapshot.earliest_offset == 4U);
    TEST_ASSERT(snapshot.total_bytes == 12U);
    TEST_ASSERT(!snapshot.finished);
    TEST_ASSERT(snapshot.gaps.size() == 1U);
    TEST_ASSERT(snapshot.gaps[0].from_offset == 0U);
    TEST_ASSERT(snapshot.gaps[0].to_offset == 4U);

    const ExecOutputStore::ReadResult all = store.read(0U, 64U);
    TEST_ASSERT(all.from_offset == 4U);
    TEST_ASSERT(all.bytes == "efghijkl");

    const ExecOutputStore::ReadResult tail = store.read(8U, 64U);
    TEST_ASSERT(tail.from_offset == 8U);
    TEST_ASSERT(tail.bytes == "ijkl");
}

void test_ack_trim_moves_the_earliest_offset_without_a_gap() {
    ExecOutputStore store(1024U);
    store.append("hello world");
    store.trim_to(6U);
    const ExecOutputStore::Snapshot snapshot = store.snapshot();
    TEST_ASSERT(snapshot.earliest_offset == 6U);
    TEST_ASSERT(snapshot.total_bytes == 11U);
    TEST_ASSERT(snapshot.gaps.empty());
    const ExecOutputStore::ReadResult rest = store.read(0U, 64U);
    TEST_ASSERT(rest.from_offset == 6U);
    TEST_ASSERT(rest.bytes == "world");
}

void test_utf8_trim_never_splits_a_character() {
    ExecOutputStore store(2U);
    store.append("a\xc3\xa9");
    const ExecOutputStore::Snapshot snapshot = store.snapshot();
    TEST_ASSERT(snapshot.earliest_offset == 1U);
    TEST_ASSERT(snapshot.total_bytes == 3U);
    const ExecOutputStore::ReadResult rest = store.read(0U, 64U);
    TEST_ASSERT(rest.bytes == "\xc3\xa9");

    const ExecOutputStore::ReadResult partial = store.read(1U, 1U);
    TEST_ASSERT(partial.from_offset == 1U);
    TEST_ASSERT(partial.bytes.empty());
}

void test_finish_records_terminal_state() {
    ExecOutputStore store(1024U);
    store.append("done");
    store.finish(7, false, 1250U);
    const ExecOutputStore::Snapshot snapshot = store.snapshot();
    TEST_ASSERT(snapshot.finished);
    TEST_ASSERT(snapshot.exit_code == 7);
    TEST_ASSERT(!snapshot.signaled);
    TEST_ASSERT(snapshot.wall_time_ms == 1250U);
}

void test_retention_floor_blocks_ack_trim() {
    ExecOutputStore store(1024U);
    store.append("abcdefgh");
    store.set_retention_floor(0U);
    store.trim_to(4U);
    TEST_ASSERT(store.earliest_offset() == 0U);
    TEST_ASSERT(store.read(0U, 64U).bytes == "abcdefgh");

    store.clear_retention_floor();
    store.trim_to(4U);
    TEST_ASSERT(store.earliest_offset() == 4U);
    TEST_ASSERT(store.read(0U, 64U).bytes == "efgh");
}

void test_contiguous_gaps_merge() {
    ExecOutputStore store(4U);
    store.append("aaaa");
    store.append("bbbb");
    store.append("cccc");
    const ExecOutputStore::Snapshot snapshot = store.snapshot();
    TEST_ASSERT(snapshot.gaps.size() == 1U);
    TEST_ASSERT(snapshot.gaps[0].from_offset == 0U);
    TEST_ASSERT(snapshot.gaps[0].to_offset == 8U);
}

} // namespace

int main() {
    test_window_trims_and_reads_absolute_offsets();
    test_ack_trim_moves_the_earliest_offset_without_a_gap();
    test_utf8_trim_never_splits_a_character();
    test_finish_records_terminal_state();
    test_contiguous_gaps_merge();
    test_retention_floor_blocks_ack_trim();
    return 0;
}
