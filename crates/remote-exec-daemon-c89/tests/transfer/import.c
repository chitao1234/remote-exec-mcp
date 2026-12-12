#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "rex/rex_envelope.h"
#include "rex/rex_fs_test.h"
#include "rex/rex_time_raw.h"

#include "cases.h"
#include "../support/transfer_fixture.h"

static void test_import_completion_backpressure(void)
{
    char directory[200], path[256], actual[16];
    tf_peer peer;
    rex_wire_TransferComplete complete;
    rex_arena arena;
    rex_size got;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    tf_peer_init(&peer);
    tf_begin_file_import(&peer, path, 100U); /* Entry size is an initial hint. */
    CHECK(tf_data(&peer, "abc") == REX_OK);
    CHECK(tf_end_entry(&peer) == REX_OK);
    peer.blocked = 1;
    CHECK(tf_complete(&peer) == REX_OK);
    CHECK(tf_flush(&peer) == REX_OK && !rex_transfer_finished(peer.transfer));
    CHECK(tf_count(&peer, REX_MSG_TRANSFER_COMPLETE) == 0U);
    peer.blocked = 0;
    rex_arena_init(&arena);
    tf_summary(&peer, &complete, &arena);
    CHECK(complete.files == 1U && complete.entries == 1U && complete.bytes == 3U);
    CHECK(complete.committed_roots.count == 1U);
    CHECK(tf_path_is(((rex_str *)complete.committed_roots.items)[0], path));
    CHECK(tf_flush(&peer) == REX_OK && tf_count(&peer, REX_MSG_TRANSFER_COMPLETE) == 1U);
    rex_transfer_abort(peer.transfer);
    CHECK(!rex_transfer_failed(peer.transfer));
    tf_read_file(path, actual, sizeof(actual), &got);
    CHECK(got == 3U && memcmp(actual, "abc", 3U) == 0);
    rex_arena_reset(&arena);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static void test_import_close_failure_backpressure(void)
{
    char directory[200], path[256];
    tf_peer peer;
    rex_wire_ErrorReply error;
    rex_arena arena;
    unsigned round;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    tf_peer_init(&peer);
    tf_begin_file_import(&peer, path, 3U);
    CHECK(tf_data(&peer, "new") == REX_OK);
    rex_fs_test_transfer_reset();
    rex_fs_test_fail_next_close_file();
    peer.blocked = 1;
    CHECK(tf_end_entry(&peer) == REX_OK);
    CHECK(rex_transfer_failed(peer.transfer) && rex_fs_test_close_file_calls() == 1U);
    for (round = 0U; round < 3U; ++round) {
        CHECK(tf_flush(&peer) == REX_OK && !rex_transfer_finished(peer.transfer));
        CHECK(rex_fs_test_close_file_calls() == 1U);
    }
    CHECK(tf_count(&peer, REX_MSG_ERROR) == 0U);
    peer.blocked = 0;
    rex_arena_init(&arena);
    tf_error(&peer, "internal_error", &error, &arena);
    tf_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
    CHECK(error.has_system && error.system.os_code == EIO);
    tf_peer_free(&peer);
    CHECK(rex_fs_test_close_file_calls() == 1U);
    rex_arena_reset(&arena);
    tf_remove_tree(directory);
}

static void test_short_write_preserves_primary_error(void)
{
    char directory[200], path[256], actual[16];
    tf_peer peer;
    rex_wire_ErrorReply error;
    const rex_wire_TransferComplete *partial;
    rex_arena arena;
    rex_size got;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    tf_peer_init(&peer);
    tf_begin_file_import(&peer, path, 7U);
    rex_fs_test_transfer_reset();
    rex_fs_test_write_prefix_then_fail(1U);
    rex_fs_test_fail_next_close_file();
    CHECK(tf_data(&peer, "payload") == REX_OK);
    CHECK(rex_fs_test_close_file_calls() == 1U);
    rex_arena_init(&arena);
    tf_error(&peer, "internal_error", &error, &arena);
    CHECK(error.has_system && error.system.os_code == ENOSPC);
    CHECK(tf_text_is(error.system.kind, "storage_full"));
    partial = tf_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
    CHECK(partial->warnings.count == 1U);
    CHECK(tf_text_is(
        ((rex_wire_TransferWarning *)partial->warnings.items)[0].code,
        "transfer_cleanup_failed"
    ));
    tf_read_file(path, actual, sizeof(actual), &got);
    CHECK(got == 1U && actual[0] == 'p');
    rex_arena_reset(&arena);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static void test_replace_partial_removal(void)
{
    char directory[200], root[256], first[300], second[300];
    tf_peer peer;
    rex_wire_ErrorReply error;
    rex_arena arena;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(root, sizeof(root), "%s/root", directory);
    snprintf(first, sizeof(first), "%s/a", root);
    snprintf(second, sizeof(second), "%s/b", root);
    tf_mkdir(root);
    tf_write_file(first, "one");
    tf_write_file(second, "two");
    tf_peer_init(&peer);
    tf_import(&peer, root, REX_WIRE_TRANSFER_OVERWRITE_REPLACE, 1U, REX_WIRE_ROOT_KIND_DIRECTORY);
    rex_fs_test_fail_unlink_after(1U);
    CHECK(tf_start_root(&peer, 0U) == REX_OK);
    CHECK(tf_exists(first) != tf_exists(second));
    rex_arena_init(&arena);
    tf_error(&peer, "internal_error", &error, &arena);
    tf_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
    CHECK(tf_details_contain(error.details, "destination_remove"));
    rex_arena_reset(&arena);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static void test_replace_removal_yields_between_steps(void)
{
    char directory[200], root[256], path[300], leaf[16];
    tf_peer peer;
    rex_wire_RootStart start;
    rex_buf body, input;
    rex_view view;
    rex_bool made_progress = REX_FALSE;
    unsigned index;
    unsigned turn;
    unsigned remaining;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(root, sizeof(root), "%s/root", directory);
    tf_mkdir(root);
    for (index = 0U; index < 48U; ++index) {
        snprintf(leaf, sizeof(leaf), "f%02u", index);
        snprintf(path, sizeof(path), "%s/%s", root, leaf);
        tf_write_file(path, "x");
    }
    tf_peer_init(&peer);
    tf_import(&peer, root, REX_WIRE_TRANSFER_OVERWRITE_REPLACE, 1U, REX_WIRE_ROOT_KIND_DIRECTORY);
    memset(&start, 0, sizeof(start));
    start.root_index = 0U;
    start.name = tf_str(peer.root_names[0]);
    rex_buf_init(&body);
    rex_buf_init(&input);
    CHECK(rex_wire_RootStart_write(&body, &start, peer.minor, NULL) == REX_OK);
    view.data = body.data;
    view.len = body.len;
    CHECK(rex_envelope_encode(&input, REX_MSG_ROOT_START, view, NULL) == REX_OK);

    CHECK(
        rex_transfer_process(peer.transfer, &input, 4U, rex_time_from_ms(1U), &made_progress, NULL)
        == REX_OK
    );
    CHECK(made_progress && input.len != 0U && tf_exists(root));
    for (index = 0U; index < 48U; ++index) {
        snprintf(leaf, sizeof(leaf), "f%02u", index);
        snprintf(path, sizeof(path), "%s/%s", root, leaf);
        CHECK(tf_exists(path));
    }

    made_progress = REX_FALSE;
    CHECK(
        rex_transfer_process(peer.transfer, &input, 4U, rex_time_from_ms(2U), &made_progress, NULL)
        == REX_OK
    );
    CHECK(made_progress && input.len != 0U);
    remaining = 0U;
    for (index = 0U; index < 48U; ++index) {
        snprintf(leaf, sizeof(leaf), "f%02u", index);
        snprintf(path, sizeof(path), "%s/%s", root, leaf);
        if (tf_exists(path))
            ++remaining;
    }
    CHECK(remaining != 0U && remaining < 48U);

    for (turn = 0U; turn < 8U && input.len != 0U; ++turn) {
        made_progress = REX_FALSE;
        CHECK(
            rex_transfer_process(
                peer.transfer,
                &input,
                4U,
                rex_time_from_ms(3U + turn),
                &made_progress,
                NULL
            )
            == REX_OK
        );
        CHECK(made_progress);
    }
    CHECK(input.len == 0U && !tf_exists(root));
    rex_buf_free(&body);
    rex_buf_free(&input);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static void test_committed_root_survives_peer_failure(void)
{
    char directory[200], first[256], second[256], actual[16];
    tf_peer peer;
    rex_wire_ErrorReply remote, error;
    const rex_wire_TransferComplete *partial;
    rex_arena arena;
    rex_size got;
    static rex_u8 details[] = {1U, 1U, 'x', 5U, 3U, 'y', 'e', 's'};

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(first, sizeof(first), "%s/first", directory);
    snprintf(second, sizeof(second), "%s/second", directory);
    tf_peer_init(&peer);
    tf_import(&peer, directory, REX_WIRE_TRANSFER_OVERWRITE_MERGE, 2U, REX_WIRE_ROOT_KIND_FILE);
    CHECK(tf_start_root(&peer, 0U) == REX_OK);
    CHECK(tf_entry(&peer, 0U, "", REX_WIRE_ENTRY_KIND_FILE, 4U) == REX_OK);
    CHECK(tf_data(&peer, "kept") == REX_OK && tf_end_entry(&peer) == REX_OK);
    CHECK(tf_start_root(&peer, 1U) == REX_OK);
    CHECK(tf_entry(&peer, 1U, "", REX_WIRE_ENTRY_KIND_FILE, 100U) == REX_OK);
    CHECK(tf_data(&peer, "prefix") == REX_OK);
    remote = tf_source_error();
    remote.details.data = details;
    remote.details.len = sizeof(details);
    rex_fs_test_transfer_reset();
    rex_fs_test_fail_next_close_file();
    peer.blocked = 1;
    CHECK(tf_peer_error(&peer, &remote) == REX_OK);
    CHECK(rex_fs_test_close_file_calls() == 1U && !rex_transfer_finished(peer.transfer));
    CHECK(tf_flush(&peer) == REX_OK && rex_fs_test_close_file_calls() == 1U);
    peer.blocked = 0;
    rex_arena_init(&arena);
    tf_error(&peer, "future_source_error", &error, &arena);
    CHECK(tf_text_is(error.kind, "future_source_kind"));
    CHECK(tf_text_is(error.message, "original source failure"));
    CHECK(error.retryable && error.has_retry_after_ms && error.retry_after_ms == 77U);
    CHECK(error.has_operation && tf_text_is(error.operation, "source-read"));
    CHECK(error.has_target && tf_text_is(error.target, "original-target"));
    CHECK(error.has_system && tf_text_is(error.system.kind, "future_system_kind"));
    CHECK(error.system.has_os_code && error.system.os_code == 123);
    CHECK(error.system.has_endpoint && tf_text_is(error.system.endpoint, "source-endpoint"));
    CHECK(
        error.details.len == sizeof(details)
        && memcmp(error.details.data, details, sizeof(details)) == 0
    );
    partial = tf_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 1U);
    CHECK(tf_path_is(((rex_str *)partial->committed_roots.items)[0], first));
    CHECK(partial->warnings.count == 1U);
    tf_read_file(first, actual, sizeof(actual), &got);
    CHECK(got == 4U && memcmp(actual, "kept", 4U) == 0);
    tf_read_file(second, actual, sizeof(actual), &got);
    CHECK(got == 6U && memcmp(actual, "prefix", 6U) == 0);
    rex_arena_reset(&arena);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static void test_import_limits(void)
{
    char directory[200], path[256];
    unsigned limit;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/root", directory);
    for (limit = 0U; limit < 3U; ++limit) {
        tf_peer peer;
        rex_wire_ErrorReply error;
        rex_arena arena;
        tf_peer_init(&peer);
        if (limit == 0U)
            peer.limits.max_entry_bytes = 2U;
        else if (limit == 1U)
            peer.limits.max_archive_bytes = 2U;
        else
            peer.limits.max_entries = 1U;
        tf_import(&peer, path, REX_WIRE_TRANSFER_OVERWRITE_MERGE, 1U, REX_WIRE_ROOT_KIND_DIRECTORY);
        CHECK(tf_start_root(&peer, 0U) == REX_OK);
        CHECK(tf_entry(&peer, 0U, "one", REX_WIRE_ENTRY_KIND_FILE, 1U) == REX_OK);
        if (limit == 2U) {
            CHECK(tf_end_entry(&peer) == REX_OK);
            CHECK(tf_entry(&peer, 0U, "two", REX_WIRE_ENTRY_KIND_FILE, 0U) == REX_OK);
        } else
            CHECK(tf_data(&peer, "abc") == REX_OK);
        rex_arena_init(&arena);
        tf_error(&peer, "transfer_limit_exceeded", &error, &arena);
        tf_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
        rex_arena_reset(&arena);
        tf_peer_free(&peer);
        tf_remove_tree(path);
    }
    tf_remove_tree(directory);
}

static void test_destination_normalization_and_parents(void)
{
    char directory[200], destination[301], expected[300], planned[320];
    unsigned variant;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    for (variant = 0U; variant < 4U; ++variant) {
        tf_peer peer;
        rex_wire_ImportOpen open;
        rex_wire_Root root;
        rex_wire_TransferAccept accept;
        rex_wire_ErrorReply error;
        rex_arena arena;
        snprintf(
            expected,
            sizeof(expected),
            "%s/%s",
            directory,
            variant >= 2U ? "missing/into" : "into"
        );
        snprintf(destination, sizeof(destination), "%s%s", expected, variant == 1U ? "/" : "");
        memset(&open, 0, sizeof(open));
        memset(&root, 0, sizeof(root));
        root.name = tf_str("source");
        root.kind = REX_WIRE_ROOT_KIND_FILE;
        open.transfer_id = tf_str("parent-test");
        open.destination = tf_str(destination);
        open.mode = REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY;
        open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_MERGE;
        open.create_parent = variant == 3U;
        open.roots.items = &root;
        open.roots.count = 1U;
        open.source_endpoint_id = tf_str("other/instance");
        open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
        tf_peer_init(&peer);
        CHECK(tf_open_import(&peer, &open) == REX_OK);
        rex_arena_init(&arena);
        if (variant == 2U) {
            tf_error(&peer, "transfer_parent_missing", &error, &arena);
            tf_partial(&error, REX_WIRE_DESTINATION_STATE_UNCHANGED, 0U);
            CHECK(!tf_exists(expected));
        } else {
            CHECK(tf_flush(&peer) == REX_OK);
            tf_read_accept(&peer, &accept, &arena);
            CHECK(accept.destination_mode == REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY);
            snprintf(planned, sizeof(planned), "%s/source", expected);
            CHECK(tf_path_is(accept.resolved_destination, planned));
            CHECK(accept.root_plan.count == 1U);
            CHECK(tf_text_is(((rex_str *)accept.root_plan.items)[0], "source"));
            CHECK(tf_start_root(&peer, 0U) == REX_OK && tf_exists(expected));
        }
        rex_arena_reset(&arena);
        tf_peer_free(&peer);
        tf_remove_tree(expected);
    }
    tf_remove_tree(directory);
}

static void test_import_envelope_limit(void)
{
    char directory[200], path[256], payload[601];
    unsigned too_large;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    memset(payload, 'x', 600U);
    payload[600] = '\0';
    for (too_large = 0U; too_large < 2U; ++too_large) {
        tf_peer peer;
        rex_wire_ErrorReply error;
        rex_arena arena;
        tf_peer_init(&peer);
        peer.limits.max_envelope_bytes = 601U - too_large;
        tf_begin_file_import(&peer, path, 600U);
        CHECK(tf_data(&peer, payload) == REX_OK);
        CHECK(rex_transfer_failed(peer.transfer) == (int)too_large);
        if (too_large) {
            rex_arena_init(&arena);
            tf_error(&peer, "bad_request", &error, &arena);
            rex_arena_reset(&arena);
        } else {
            rex_wire_TransferComplete complete;
            CHECK(tf_end_entry(&peer) == REX_OK && tf_complete(&peer) == REX_OK);
            rex_arena_init(&arena);
            tf_summary(&peer, &complete, &arena);
            CHECK(complete.bytes == 600U);
            rex_arena_reset(&arena);
        }
        tf_peer_free(&peer);
        CHECK(rex_fs_unlink(path, NULL) == REX_OK);
    }
    tf_remove_tree(directory);
}

static void test_destination_symlink_policy(void)
{
    char directory[200], target[256], link[256], actual[16];
    unsigned follow;

    tf_reset_faults();
    if (!tf_has_symlinks()) {
        test_case_skip("host filesystem does not support symbolic links");
        return;
    }
    tf_tempdir(directory, sizeof(directory));
    snprintf(target, sizeof(target), "%s/actual", directory);
    snprintf(link, sizeof(link), "%s/link", directory);
    for (follow = 0U; follow < 2U; ++follow) {
        tf_peer peer;
        rex_wire_ImportOpen open;
        rex_wire_Root root;
        rex_wire_TransferAccept accept;
        rex_arena arena;
        rex_fs_meta meta;
        rex_size got;
        tf_write_file(target, "old");
        CHECK(rex_fs_symlink("actual", link, NULL) == REX_OK);
        tf_peer_init(&peer);
        peer.minor = 1U;
        memset(&open, 0, sizeof(open));
        memset(&root, 0, sizeof(root));
        root.name = tf_str("source");
        root.kind = REX_WIRE_ROOT_KIND_FILE;
        open.transfer_id = tf_str("symlink-test");
        open.destination = tf_str(link);
        open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
        open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_MERGE;
        open.roots.items = &root;
        open.roots.count = 1U;
        open.source_endpoint_id = tf_str("other/instance");
        open.has_destination_symlink_mode = REX_TRUE;
        open.destination_symlink_mode = follow ? REX_WIRE_TRANSFER_DESTINATION_SYMLINK_MODE_FOLLOW
                                               : REX_WIRE_TRANSFER_DESTINATION_SYMLINK_MODE_REPLACE;
        open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
        CHECK(tf_open_import(&peer, &open) == REX_OK && tf_flush(&peer) == REX_OK);
        rex_arena_init(&arena);
        tf_read_accept(&peer, &accept, &arena);
        CHECK(accept.root_plan.count == 1U);
        CHECK(tf_start_root(&peer, 0U) == REX_OK);
        CHECK(tf_entry(&peer, 0U, "", REX_WIRE_ENTRY_KIND_FILE, 3U) == REX_OK);
        CHECK(tf_data(&peer, "new") == REX_OK && tf_end_entry(&peer) == REX_OK);
        CHECK(tf_complete(&peer) == REX_OK);
        tf_drain(&peer);
        CHECK(!rex_transfer_failed(peer.transfer));
        CHECK(rex_fs_lstat(link, &meta, NULL) == REX_OK);
        CHECK((meta.kind == REX_FS_KIND_SYMLINK) == (int)follow);
        tf_read_file(target, actual, sizeof(actual), &got);
        CHECK(got == 3U && memcmp(actual, follow ? "new" : "old", 3U) == 0);
        rex_arena_reset(&arena);
        tf_peer_free(&peer);
        CHECK(rex_fs_unlink(link, NULL) == REX_OK);
    }
    tf_remove_tree(directory);
}

static void test_import_rejects_inner_symlink(void)
{
    char directory[200], root[256], outside[256], link[300], escaped[300];
    tf_peer peer;
    rex_wire_ErrorReply error;
    rex_arena arena;

    tf_reset_faults();
    if (!tf_has_symlinks()) {
        test_case_skip("host filesystem does not support symbolic links");
        return;
    }
    tf_tempdir(directory, sizeof(directory));
    snprintf(root, sizeof(root), "%s/root", directory);
    snprintf(outside, sizeof(outside), "%s/outside", directory);
    snprintf(link, sizeof(link), "%s/link", root);
    snprintf(escaped, sizeof(escaped), "%s/file", outside);
    tf_mkdir(root);
    tf_mkdir(outside);
    CHECK(rex_fs_symlink("../outside", link, NULL) == REX_OK);
    tf_peer_init(&peer);
    tf_import(&peer, root, REX_WIRE_TRANSFER_OVERWRITE_MERGE, 1U, REX_WIRE_ROOT_KIND_DIRECTORY);
    CHECK(tf_start_root(&peer, 0U) == REX_OK);
    CHECK(tf_entry(&peer, 0U, "link/file", REX_WIRE_ENTRY_KIND_FILE, 0U) == REX_OK);
    rex_arena_init(&arena);
    tf_error(&peer, "bad_request", &error, &arena);
    CHECK(!tf_exists(escaped));
    rex_arena_reset(&arena);
    tf_peer_free(&peer);
    tf_remove_tree(directory);
}

static const test_case cases[] = {
    {"import_completion_backpressure", test_import_completion_backpressure},
    {"import_close_failure_backpressure", test_import_close_failure_backpressure},
    {"short_write_preserves_primary_error", test_short_write_preserves_primary_error},
    {"replace_partial_removal", test_replace_partial_removal},
    {"replace_removal_yields_between_steps", test_replace_removal_yields_between_steps},
    {"committed_root_survives_peer_failure", test_committed_root_survives_peer_failure},
    {"import_limits", test_import_limits},
    {"destination_normalization_and_parents", test_destination_normalization_and_parents},
    {"import_envelope_limit", test_import_envelope_limit},
    {"destination_symlink_policy", test_destination_symlink_policy},
    {"import_rejects_inner_symlink", test_import_rejects_inner_symlink},
};

const test_case_group transfer_import_cases = {cases, REX_ARRAY_SIZE(cases)};
