#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "rex/rex_fs_test.h"
#include "rex/rex_time_raw.h"

#include "cases.h"
#include "../support/transfer_fixture.h"

static void grow_source_after_entry(void *ctx, rex_message_kind kind)
{
    if (kind == REX_MSG_ENTRY_START)
        tf_write_file((const char *)ctx, "payload");
}

static void test_export_flow_control_and_size_change(void)
{
    char directory[200], path[256];
    tf_peer peer;
    rex_wire_TransferComplete complete;
    rex_wire_TransferWarning *warnings;
    rex_arena arena;
    rex_view data;
    unsigned round;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/payload", directory);
    tf_write_file(path, "old");
    tf_peer_init(&peer);
    tf_export(&peer, path);
    tf_accept_export(&peer);
    /* Change the file after its EntryStart has published the initial size,
       before the producer opens and reads it. */
    peer.after_frame = grow_source_after_entry;
    peer.frame_ctx = path;
    peer.window = 0U;
    rex_fs_test_transfer_reset();
    for (round = 0U; round < 3U; ++round)
        CHECK(tf_flush(&peer) == REX_OK);
    CHECK(rex_fs_test_read_calls() == 0U && tf_count(&peer, REX_MSG_RAW_DATA) == 0U);
    peer.window = 1024U * 1024U;
    rex_arena_init(&arena);
    tf_summary(&peer, &complete, &arena);
    data = tf_last(&peer, REX_MSG_RAW_DATA);
    CHECK(data.len == 7U && memcmp(data.data, "payload", 7U) == 0);
    CHECK(complete.bytes == 7U && complete.entries == 1U);
    CHECK(complete.warnings.count == 1U);
    warnings = (rex_wire_TransferWarning *)complete.warnings.items;
    CHECK(tf_text_is(warnings[0].code, "transfer_source_size_changed"));
    rex_arena_reset(&arena);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static void test_export_read_failure(void)
{
    char directory[200], path[256];
    tf_peer peer;
    rex_wire_ErrorReply error;
    rex_arena arena;
    unsigned reads;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/payload", directory);
    tf_write_file(path, "payload");
    tf_peer_init(&peer);
    tf_export(&peer, path);
    tf_accept_export(&peer);
    rex_fs_test_transfer_reset();
    rex_fs_test_fail_next_read();
    rex_fs_test_fail_next_close_file();
    rex_arena_init(&arena);
    tf_error(&peer, "internal_error", &error, &arena);
    CHECK(error.has_system && error.system.os_code == EIO);
    CHECK(tf_details_contain(error.details, "source_read"));
    CHECK(rex_fs_test_close_file_calls() == 1U);
    reads = rex_fs_test_read_calls();
    rex_transfer_abort(peer.transfer);
    CHECK(tf_flush(&peer) == REX_OK && rex_fs_test_read_calls() == reads);
    tf_peer_free(&peer);
    CHECK(rex_fs_test_close_file_calls() == 1U);
    rex_arena_reset(&arena);
    tf_remove_tree(directory);
}

static void test_transport_failure_stops_production(void)
{
    char directory[200], path[256];
    tf_peer peer;
    unsigned reads;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    tf_write_file(path, "payload");
    tf_peer_init(&peer);
    tf_export(&peer, path);
    tf_accept_export(&peer);
    peer.send_result = REX_ERR_IO;
    rex_fs_test_transfer_reset();
    CHECK(tf_flush(&peer) == REX_ERR_IO);
    reads = rex_fs_test_read_calls();
    rex_transfer_abort(peer.transfer);
    CHECK(rex_transfer_finished(peer.transfer));
    CHECK(tf_flush(&peer) == REX_OK && rex_fs_test_read_calls() == reads);
    CHECK(tf_count(&peer, REX_MSG_ERROR) == 0U);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static void test_export_peer_error(void)
{
    char directory[200], path[256];
    tf_peer peer;
    rex_wire_ErrorReply remote = tf_source_error();

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    tf_write_file(path, "payload");
    tf_peer_init(&peer);
    tf_export(&peer, path);
    tf_accept_export(&peer);
    rex_fs_test_transfer_reset();
    CHECK(tf_peer_error(&peer, &remote) == REX_OK);
    tf_drain(&peer);
    CHECK(rex_transfer_failed(peer.transfer) && rex_fs_test_read_calls() == 0U);
    CHECK(tf_count(&peer, REX_MSG_ERROR) == 0U && tf_count(&peer, REX_MSG_RAW_DATA) == 0U);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static void test_export_entry_limit(void)
{
    char directory[200], path[256];
    tf_peer peer;
    rex_wire_ErrorReply error;
    rex_arena arena;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/one", directory);
    tf_write_file(path, "");
    snprintf(path, sizeof(path), "%s/two", directory);
    tf_write_file(path, "");
    tf_peer_init(&peer);
    peer.limits.max_entries = 1U;
    tf_export(&peer, directory);
    tf_accept_export(&peer);
    rex_arena_init(&arena);
    tf_error(&peer, "transfer_limit_exceeded", &error, &arena);
    rex_arena_reset(&arena);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static void test_export_plan_budget(void)
{
    char directory[200], source[256], pattern[4096];
    unsigned over;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(source, sizeof(source), "%s/file", directory);
    tf_write_file(source, "");
    memset(pattern, 'x', sizeof(pattern));
    for (over = 0U; over < 2U; ++over) {
        tf_peer peer;
        rex_wire_ExportOpen open;
        rex_str source_item = tf_str(source), excludes[17];
        rex_wire_ErrorReply error;
        rex_arena arena;
        rex_size remaining = 65536U + over - strlen(source);
        unsigned count = 0U;
        while (remaining != 0U) {
            rex_size len = remaining < 4095U ? remaining : 4095U;
            CHECK(count < REX_ARRAY_SIZE(excludes));
            excludes[count].data = pattern;
            excludes[count++].len = len;
            remaining -= len;
        }
        tf_peer_init(&peer);
        memset(&open, 0, sizeof(open));
        open.sources.items = &source_item;
        open.sources.count = 1U;
        open.exclude.items = excludes;
        open.exclude.count = count;
        open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
        CHECK(tf_open_export(&peer, &open) == REX_OK);
        CHECK(rex_transfer_failed(peer.transfer) == (int)over);
        if (over) {
            rex_arena_init(&arena);
            tf_error(&peer, "transfer_limit_exceeded", &error, &arena);
            rex_arena_reset(&arena);
        } else {
            CHECK(tf_flush(&peer) == REX_OK);
            CHECK(tf_count(&peer, REX_MSG_ROOTS) == 1U);
        }
        tf_peer_free(&peer);
    }
    tf_remove_tree(directory);
}

static void test_export_excluded_walk_yields(void)
{
    char directory[200], path[256], leaf[16];
    tf_peer peer;
    rex_wire_ExportOpen open;
    rex_str source, exclude;
    rex_wire_Roots roots;
    rex_arena arena;
    rex_wire_TransferComplete complete;
    rex_bool made_progress = REX_FALSE;
    unsigned index;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    for (index = 0U; index < 40U; ++index) {
        snprintf(leaf, sizeof(leaf), "f%02u", index);
        snprintf(path, sizeof(path), "%s/%s", directory, leaf);
        tf_write_file(path, "");
    }
    tf_peer_init(&peer);
    memset(&open, 0, sizeof(open));
    source = tf_str(directory);
    exclude = tf_str("f*");
    open.sources.items = &source;
    open.sources.count = 1U;
    open.exclude.items = &exclude;
    open.exclude.count = 1U;
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(tf_open_export(&peer, &open) == REX_OK);
    CHECK(tf_flush(&peer) == REX_OK);
    rex_arena_init(&arena);
    CHECK(
        rex_wire_Roots_decode(tf_last(&peer, REX_MSG_ROOTS), &roots, &arena, peer.minor, NULL)
        == REX_OK
    );
    CHECK(roots.roots.count == 1U);
    {
        rex_str name = ((rex_wire_Root *)roots.roots.items)[0].name;

        CHECK(name.len < sizeof(peer.root_names[0]));
        memcpy(peer.root_names[0], name.data, name.len);
        peer.root_names[0][name.len] = '\0';
    }
    peer.roots = 1U;
    rex_arena_reset(&arena);
    tf_accept_export(&peer);

    CHECK(
        rex_transfer_flush(peer.transfer, 65536U, rex_time_from_ms(1U), &made_progress, NULL)
        == REX_OK
    );
    CHECK(made_progress && tf_count(&peer, REX_MSG_TRANSFER_COMPLETE) == 0U);
    tf_drain(&peer);
    rex_arena_init(&arena);
    tf_summary(&peer, &complete, &arena);
    CHECK(complete.entries == 1U);
    rex_arena_reset(&arena);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static const test_case cases[] = {
    {"export_flow_control_and_size_change", test_export_flow_control_and_size_change},
    {"export_read_failure", test_export_read_failure},
    {"transport_failure_stops_production", test_transport_failure_stops_production},
    {"export_peer_error", test_export_peer_error},
    {"export_entry_limit", test_export_entry_limit},
    {"export_plan_budget", test_export_plan_budget},
    {"export_excluded_walk_yields", test_export_excluded_walk_yields},
};

const test_case_group transfer_export_cases = {cases, REX_ARRAY_SIZE(cases)};
