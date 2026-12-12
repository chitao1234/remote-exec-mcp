#include <stdio.h>
#include <string.h>
#include "rex/rex_envelope.h"
#include "rex/rex_fs_test.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_transfer_test.h"
#include "rex/rex_wire_test.h"

#include "cases.h"
#include "../support/transfer_fixture.h"

static void test_error_backpressure(void)
{
    tf_peer peer;
    rex_wire_ExportOpen open;
    rex_wire_ErrorReply error;
    rex_arena arena;
    unsigned round;

    tf_reset_faults();
    tf_peer_init(&peer);
    peer.blocked = 1;
    memset(&open, 0, sizeof(open));
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(tf_open_export(&peer, &open) == REX_OK);
    CHECK(rex_transfer_failed(peer.transfer) && !rex_transfer_finished(peer.transfer));
    for (round = 0U; round < 3U; ++round)
        CHECK(tf_flush(&peer) == REX_OK);
    CHECK(peer.count == 0U && !rex_transfer_finished(peer.transfer));
    peer.blocked = 0;
    rex_arena_init(&arena);
    tf_error(&peer, "transfer_limit_exceeded", &error, &arena);
    CHECK(tf_flush(&peer) == REX_OK && peer.count == 1U);
    rex_transfer_abort(peer.transfer);
    CHECK(rex_transfer_failed(peer.transfer));
    rex_arena_reset(&arena);
    tf_peer_free(&peer);
}

static void test_unsendable_open_error(void)
{
    tf_peer peer;
    rex_wire_ExportOpen open;

    tf_reset_faults();
    tf_peer_init(&peer);
    memset(&open, 0, sizeof(open));
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    rex_transfer_test_fail_terminal(REX_MSG_ERROR);
    CHECK(tf_open_export(&peer, &open) == REX_ERR_NOMEM);
    CHECK(peer.transfer != NULL && rex_transfer_failed(peer.transfer));
    CHECK(tf_flush(&peer) == REX_ERR_NOMEM);
    CHECK(tf_flush(&peer) == REX_ERR_NOMEM && peer.count == 0U);
    tf_peer_free(&peer);
}

static void test_directory_close_failure(void)
{
    char directory[200], root[256], child[300];
    unsigned importing;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(root, sizeof(root), "%s/root", directory);
    snprintf(child, sizeof(child), "%s/child", root);
    tf_mkdir(root);
    tf_write_file(child, "old");
    for (importing = 0U; importing < 2U; ++importing) {
        tf_peer peer;
        rex_wire_ErrorReply error;
        rex_arena arena;
        tf_peer_init(&peer);
        if (importing)
            tf_import(
                &peer,
                root,
                REX_WIRE_TRANSFER_OVERWRITE_REPLACE,
                1U,
                REX_WIRE_ROOT_KIND_DIRECTORY
            );
        else {
            tf_export(&peer, root);
            tf_accept_export(&peer);
        }
        rex_fs_test_fail_close_dir(1);
        if (importing)
            CHECK(tf_start_root(&peer, 0U) == REX_OK);
        else
            tf_drain(&peer);
        rex_fs_test_fail_close_dir(0);
        rex_arena_init(&arena);
        tf_error(&peer, "internal_error", &error, &arena);
        CHECK(error.has_system && error.system.has_os_code);
        if (importing) {
            tf_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
            CHECK(!tf_exists(child));
        }
        rex_arena_reset(&arena);
        tf_peer_free(&peer);
    }
    tf_remove_tree(directory);
}

static void test_terminal_encoding_failure(void)
{
    char directory[200], path[256];
    unsigned complete;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    for (complete = 0U; complete < 2U; ++complete) {
        tf_peer peer;
        rex_wire_ErrorReply remote = tf_source_error();
        tf_peer_init(&peer);
        tf_begin_file_import(&peer, path, 0U);
        rex_fs_test_transfer_reset();
        CHECK(tf_end_entry(&peer) == REX_OK);
        rex_transfer_test_fail_terminal(complete ? REX_MSG_TRANSFER_COMPLETE : REX_MSG_ERROR);
        CHECK((complete ? tf_complete(&peer) : tf_peer_error(&peer, &remote)) == REX_ERR_NOMEM);
        CHECK(rex_transfer_failed(peer.transfer) == !complete);
        CHECK(tf_flush(&peer) == REX_ERR_NOMEM && tf_flush(&peer) == REX_ERR_NOMEM);
        CHECK(!rex_transfer_finished(peer.transfer));
        CHECK(
            tf_count(&peer, REX_MSG_ERROR) == 0U && tf_count(&peer, REX_MSG_TRANSFER_COMPLETE) == 0U
        );
        CHECK(rex_fs_test_close_file_calls() == 1U && tf_exists(path));
        tf_peer_free(&peer);
        CHECK(rex_fs_test_close_file_calls() == 1U);
        CHECK(rex_fs_unlink(path, NULL) == REX_OK);
    }
    tf_remove_tree(directory);
}

static void test_timeout_and_peer_error_before_delivery(void)
{
    char directory[200], path[256];
    unsigned timeout;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    for (timeout = 0U; timeout < 2U; ++timeout) {
        tf_peer peer;
        rex_wire_ErrorReply remote = tf_source_error(), error;
        rex_arena arena;
        tf_peer_init(&peer);
        peer.limits.request_timeout_ms = 100U;
        tf_begin_file_import(&peer, path, 0U);
        CHECK(tf_end_entry(&peer) == REX_OK && tf_complete(&peer) == REX_OK);
        peer.blocked = 1;
        CHECK(tf_flush(&peer) == REX_OK && !rex_transfer_finished(peer.transfer));
        if (timeout) {
            rex_transfer_touch(peer.transfer, rex_time_from_ms(10U));
            CHECK(rex_transfer_expire(peer.transfer, rex_time_from_ms(109U), NULL) == REX_OK);
            CHECK(!rex_transfer_failed(peer.transfer));
            CHECK(rex_transfer_expire(peer.transfer, rex_time_from_ms(110U), NULL) == REX_OK);
        } else
            CHECK(tf_peer_error(&peer, &remote) == REX_OK);
        CHECK(
            rex_transfer_failed(peer.transfer) && tf_count(&peer, REX_MSG_TRANSFER_COMPLETE) == 0U
        );
        peer.blocked = 0;
        rex_arena_init(&arena);
        tf_error(&peer, timeout ? "request_timeout" : "future_source_error", &error, &arena);
        tf_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 1U);
        rex_arena_reset(&arena);
        tf_peer_free(&peer);
        CHECK(rex_fs_unlink(path, NULL) == REX_OK);
    }
    tf_remove_tree(directory);
}

static void test_decode_failures(void)
{
    char directory[200], path[256];
    unsigned oom;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    for (oom = 0U; oom < 2U; ++oom) {
        tf_peer peer;
        rex_wire_EntryStart entry;
        rex_wire_ErrorReply error;
        rex_buf body;
        rex_arena arena;
        rex_u8 invalid = 0xffU;
        tf_peer_init(&peer);
        tf_begin_file_import(&peer, path, 0U);
        CHECK(tf_end_entry(&peer) == REX_OK);
        rex_buf_init(&body);
        if (oom) {
            memset(&entry, 0, sizeof(entry));
            entry.rel_path = tf_str("allocation-probe");
            entry.kind = REX_WIRE_ENTRY_KIND_FILE;
            CHECK(rex_wire_EntryStart_write(&body, &entry, 0U, NULL) == REX_OK);
            rex_arena_test_fail_alloc(1);
        } else
            CHECK(rex_buf_append(&body, &invalid, 1U, NULL) == REX_OK);
        CHECK(tf_process_body(&peer, REX_MSG_ENTRY_START, &body) == REX_OK);
        rex_arena_test_fail_alloc(0);
        rex_arena_init(&arena);
        tf_error(&peer, oom ? "internal_error" : "bad_request", &error, &arena);
        CHECK(tf_text_is(error.kind, oom ? "internal" : "invalid_input"));
        rex_arena_reset(&arena);
        rex_buf_free(&body);
        tf_peer_free(&peer);
        CHECK(rex_fs_unlink(path, NULL) == REX_OK);
    }
    tf_remove_tree(directory);
}

static void test_terminal_snapshot_uses_reserved_storage(void)
{
    char directory[200], path[256];
    unsigned failed;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    for (failed = 0U; failed < 2U; ++failed) {
        tf_peer peer;
        rex_wire_TransferComplete complete;
        rex_wire_ErrorReply error;
        rex_arena arena;
        rex_buf body, input;
        rex_view view;
        rex_bool made_progress = REX_FALSE;
        tf_peer_init(&peer);
        tf_begin_file_import(&peer, path, 0U);
        CHECK(tf_end_entry(&peer) == REX_OK);
        rex_buf_init(&body);
        rex_buf_init(&input);
        memset(&complete, 0, sizeof(complete));
        complete.destination_state = REX_WIRE_DESTINATION_STATE_CREATED;
        if (!failed)
            CHECK(rex_wire_TransferComplete_write(&body, &complete, 0U, NULL) == REX_OK);
        /* Invalid RawData needs no decoding allocation. Prebuild the input so
           this verifies terminal snapshot construction and delivery only. */
        view.data = body.data;
        view.len = body.len;
        CHECK(
            rex_envelope_encode(
                &input,
                failed ? REX_MSG_RAW_DATA : REX_MSG_TRANSFER_COMPLETE,
                view,
                NULL
            )
            == REX_OK
        );
        rex_buf_test_fail_alloc(1);
        rex_arena_test_fail_alloc(1);
        CHECK(
            rex_transfer_process(
                peer.transfer,
                &input,
                4U,
                rex_time_from_ms(1U),
                &made_progress,
                NULL
            )
            == REX_OK
        );
        CHECK(tf_flush(&peer) == REX_OK);
        rex_buf_test_fail_alloc(0);
        rex_arena_test_fail_alloc(0);
        rex_arena_init(&arena);
        if (failed) {
            tf_error(&peer, "bad_request", &error, &arena);
            tf_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
        } else {
            tf_summary(&peer, &complete, &arena);
            CHECK(complete.committed_roots.count == 1U);
        }
        rex_arena_reset(&arena);
        rex_buf_free(&body);
        rex_buf_free(&input);
        tf_peer_free(&peer);
        CHECK(rex_fs_unlink(path, NULL) == REX_OK);
    }
    tf_remove_tree(directory);
}

static const test_case cases[] = {
    {"error_backpressure", test_error_backpressure},
    {"unsendable_open_error", test_unsendable_open_error},
    {"directory_close_failure", test_directory_close_failure},
    {"terminal_encoding_failure", test_terminal_encoding_failure},
    {"timeout_and_peer_error_before_delivery", test_timeout_and_peer_error_before_delivery},
    {"decode_failures", test_decode_failures},
    {"terminal_snapshot_uses_reserved_storage", test_terminal_snapshot_uses_reserved_storage},
};

const test_case_group transfer_delivery_cases = {cases, REX_ARRAY_SIZE(cases)};
