#include <stdio.h>
#include <string.h>
#include "rex/rex_platform.h"
#include "rex/rex_transfer_test.h"

#include "cases.h"
#include "../support/transfer_fixture.h"

static void test_root_and_terminal_order(void)
{
    char directory[200], first[256], second[256];
    unsigned late;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(first, sizeof(first), "%s/first", directory);
    snprintf(second, sizeof(second), "%s/second", directory);
    for (late = 0U; late < 2U; ++late) {
        tf_peer peer;
        rex_wire_ErrorReply error;
        rex_arena arena;
        tf_peer_init(&peer);
        tf_import(
            &peer,
            directory,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            late ? 1U : 2U,
            REX_WIRE_ROOT_KIND_DIRECTORY
        );
        CHECK(tf_start_root(&peer, 0U) == REX_OK);
        CHECK(tf_entry(&peer, 0U, "", REX_WIRE_ENTRY_KIND_DIRECTORY, 0U) == REX_OK);
        if (late) {
            CHECK(tf_end_entry(&peer) == REX_OK && tf_complete(&peer) == REX_OK);
            CHECK(tf_entry(&peer, 0U, "late", REX_WIRE_ENTRY_KIND_FILE, 0U) == REX_OK);
        } else {
            CHECK(tf_start_root(&peer, 1U) == REX_OK);
            CHECK(!tf_exists(second));
        }
        rex_arena_init(&arena);
        tf_error(&peer, "bad_request", &error, &arena);
        tf_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, late);
        rex_arena_reset(&arena);
        tf_peer_free(&peer);
        if (tf_exists(first))
            tf_remove_tree(first);
    }
    tf_remove_tree(directory);
}

static void test_path_limit_boundaries(void)
{
    char directory[200], path[256];
    unsigned exporting, too_long;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/file", directory);
    for (exporting = 0U; exporting < 2U; ++exporting) {
        if (exporting)
            tf_write_file(path, "payload");
        for (too_long = 0U; too_long < 2U; ++too_long) {
            tf_peer peer;
            rex_wire_ErrorReply error;
            rex_arena arena;
            tf_peer_init(&peer);
            peer.limits.max_path_bytes = strlen(path) - too_long;
            if (exporting)
                tf_export(&peer, path);
            else
                tf_import(
                    &peer,
                    path,
                    REX_WIRE_TRANSFER_OVERWRITE_FAIL,
                    1U,
                    REX_WIRE_ROOT_KIND_FILE
                );
            CHECK(rex_transfer_failed(peer.transfer) == (int)too_long);
            if (too_long) {
                rex_arena_init(&arena);
                tf_error(&peer, "transfer_limit_exceeded", &error, &arena);
                rex_arena_reset(&arena);
            }
            tf_peer_free(&peer);
        }
    }
    tf_remove_tree(directory);
}

static void test_nested_path_limit_boundaries(void)
{
    char directory[200], root[256], leaf[300];
    unsigned exporting, too_long;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(root, sizeof(root), "%s/root", directory);
    snprintf(leaf, sizeof(leaf), "%s/leaf", root);
    for (exporting = 0U; exporting < 2U; ++exporting) {
        if (exporting) {
            tf_mkdir(root);
            tf_write_file(leaf, "x");
        }
        for (too_long = 0U; too_long < 2U; ++too_long) {
            tf_peer peer;
            rex_wire_ErrorReply error;
            rex_wire_TransferComplete complete;
            rex_arena arena;
            tf_peer_init(&peer);
            peer.limits.max_path_bytes = strlen(leaf) - too_long;
            if (exporting) {
                tf_export(&peer, root);
                tf_accept_export(&peer);
            } else {
                tf_import(
                    &peer,
                    root,
                    REX_WIRE_TRANSFER_OVERWRITE_MERGE,
                    1U,
                    REX_WIRE_ROOT_KIND_DIRECTORY
                );
                CHECK(tf_start_root(&peer, 0U) == REX_OK);
                CHECK(tf_entry(&peer, 0U, "leaf", REX_WIRE_ENTRY_KIND_FILE, 0U) == REX_OK);
                if (!too_long)
                    CHECK(tf_end_entry(&peer) == REX_OK && tf_complete(&peer) == REX_OK);
                CHECK(tf_exists(leaf) == !too_long);
            }
            rex_arena_init(&arena);
            if (too_long)
                tf_error(&peer, "transfer_limit_exceeded", &error, &arena);
            else
                tf_summary(&peer, &complete, &arena);
            rex_arena_reset(&arena);
            tf_peer_free(&peer);
            if (!exporting)
                tf_remove_tree(root);
        }
    }
    tf_remove_tree(directory);
}

static void test_open_rejections(void)
{
    char directory[200], path[256];
    unsigned reason;

    tf_reset_faults();
    tf_tempdir(directory, sizeof(directory));
    snprintf(path, sizeof(path), "%s/source", directory);
    tf_write_file(path, "old");
    for (reason = 0U; reason < 6U; ++reason) {
        tf_peer peer;
        rex_wire_ImportOpen open;
        rex_wire_Root roots[2];
        rex_wire_ErrorReply error;
        rex_arena arena;
        const char *code = "bad_request";
        tf_peer_init(&peer);
        memset(&open, 0, sizeof(open));
        memset(roots, 0, sizeof(roots));
        roots[0].name = roots[1].name = tf_str("source");
        roots[0].kind = roots[1].kind = REX_WIRE_ROOT_KIND_FILE;
        open.transfer_id = tf_str("reject-test");
        open.destination = tf_str(directory);
        open.mode = REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY;
        open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_MERGE;
        open.roots.items = roots;
        open.roots.count = 1U;
        open.source_endpoint_id = tf_str("other/instance");
        open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
        if (reason == 0U) {
            open.roots.count = 0U;
            code = "transfer_limit_exceeded";
        } else if (reason == 1U) {
            open.destination = tf_str("relative");
            code = "transfer_path_not_absolute";
        } else if (reason == 2U) {
            roots[0].has_source_path = REX_TRUE;
            roots[0].source_path = tf_str(path);
            open.destination = tf_str(path);
            open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
            open.source_endpoint_id = tf_str("daemon/instance");
            code = "transfer_destination_exists";
        } else if (reason == 3U) {
            open.roots.count = 2U;
            code = "transfer_destination_exists";
        } else if (reason == 4U) {
            open.compression = REX_WIRE_TRANSFER_COMPRESSION_ZSTD;
            code = "transfer_compression_unsupported";
        } else {
            open.destination = tf_str("\xff");
            code = "transfer_destination_unsupported";
        }
        CHECK(tf_open_import(&peer, &open) == REX_OK);
        rex_arena_init(&arena);
        tf_error(&peer, code, &error, &arena);
        tf_partial(&error, REX_WIRE_DESTINATION_STATE_UNCHANGED, 0U);
        rex_arena_reset(&arena);
        tf_peer_free(&peer);
    }
    tf_remove_tree(directory);
}

static void test_path_component_rules(void)
{
    char long_name[257];
    tf_reset_faults();
    CHECK(rex_transfer_test_component_valid("plain"));
    CHECK(!rex_transfer_test_component_valid(""));
    CHECK(!rex_transfer_test_component_valid("."));
    CHECK(!rex_transfer_test_component_valid(".."));
    CHECK(!rex_transfer_test_component_valid("a/b"));
    memset(long_name, 'x', 256U);
    long_name[256] = '\0';
    CHECK(!rex_transfer_test_component_valid(long_name));
#if defined(REX_PLATFORM_OS2)
    CHECK(!rex_transfer_test_component_valid("a\\b"));
    CHECK(!rex_transfer_test_component_valid("a:b"));
    CHECK(!rex_transfer_test_component_valid("name."));
    CHECK(!rex_transfer_test_component_valid("name "));
    CHECK(rex_transfer_test_reserved_name("CON"));
    CHECK(rex_transfer_test_reserved_name("con.txt"));
    CHECK(rex_transfer_test_reserved_name("LPT1"));
    CHECK(!rex_transfer_test_reserved_name("COM0"));
#else
    CHECK(rex_transfer_test_component_valid("a\\b"));
    CHECK(rex_transfer_test_component_valid("name."));
    CHECK(!rex_transfer_test_reserved_name("CON"));
#endif
}

static void test_exclude_glob_matching(void)
{
    static const struct {
        const char *pattern;
        const char *path;
        int matches;
    } cases[] = {
        {"*.tmp", "file.tmp", 1},
        {"*.tmp", "dir/file.tmp", 0},
        {"**/*.tmp", "dir/file.tmp", 1},
        {"a?c", "abc", 1},
        {"a?c", "a/c", 0},
        {"file[0-9].txt", "file7.txt", 1},
        {"file[!0-9].txt", "filex.txt", 1},
        {"file[!0-9].txt", "file7.txt", 0},
        {"**/cache/**", "a/cache/x", 1},
        {"**/cache/**", "a/notcache/x", 0},
        {"literal\\*.txt", "literal*.txt", 1},
        {"literal\\*.txt", "literalX.txt", 0}
    };
    unsigned index;
    tf_reset_faults();
    for (index = 0U; index < REX_ARRAY_SIZE(cases); ++index) {
        CHECK(rex_transfer_test_exclude_pattern_valid(cases[index].pattern));
        CHECK(
            rex_transfer_test_exclude_match(cases[index].pattern, cases[index].path)
            == cases[index].matches
        );
    }
    CHECK(!rex_transfer_test_exclude_pattern_valid("[broken"));
    CHECK(!rex_transfer_test_exclude_pattern_valid("{a,b}"));
    CHECK(!rex_transfer_test_exclude_pattern_valid("trailing\\"));
    CHECK(!rex_transfer_test_exclude_pattern_valid(NULL));
    CHECK(!rex_transfer_test_exclude_match(NULL, "file"));
}

static const test_case cases[] = {
    {"root_and_terminal_order", test_root_and_terminal_order},
    {"path_limit_boundaries", test_path_limit_boundaries},
    {"nested_path_limit_boundaries", test_nested_path_limit_boundaries},
    {"open_rejections", test_open_rejections},
    {"path_component_rules", test_path_component_rules},
    {"exclude_glob_matching", test_exclude_glob_matching},
};

const test_case_group transfer_rules_cases = {cases, REX_ARRAY_SIZE(cases)};
