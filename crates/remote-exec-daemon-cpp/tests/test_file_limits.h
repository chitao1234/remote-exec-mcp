#pragma once

#include <string>

#include "policy/file_ops.h"
#include "rpc/file_request_utils.h"
#include "runtime/route_context.h"
#include "test_assert.h"
#include "test_filesystem.h"

inline void run_file_limit_tests() {
    const auto root = test_fs::unique_test_root("cpp-file-limits");
    test_fs::create_directories(root);
    const auto file = root / "bounded.txt";
    test_fs::write_file_bytes(file, "abc\n");
    const std::string workdir = root.string();
    const std::string windows_posix_root;
    const PathResolutionContext paths(workdir, windows_posix_root, nullptr);
    const TextDecodeSettings settings;
    FileReadRequestSpec read;
    read.path = "bounded.txt";
    read.has_offset = false;
    read.offset = 0U;
    read.limit = 10U;
    read.max_bytes = 4U;
    TEST_ASSERT(read_file_text(paths, settings, read).lines_returned == 1U);

    FileEditRequestSpec edit;
    edit.path = read.path;
    edit.old_string = "abc";
    edit.new_string = "def";
    edit.replace_all = false;
    edit.max_bytes = 4U;
    TEST_ASSERT(edit_file_text(paths, settings, edit).replacements == 1U);
    TEST_ASSERT(test_fs::read_file_bytes(file) == "def\n");

    FileWriteRequestSpec write;
    write.path = read.path;
    write.content = "new\n";
    write.max_bytes = 4U;
    TEST_ASSERT(!write_file_text(paths, settings, write).created);
    TEST_ASSERT(test_fs::read_file_bytes(file) == write.content);

    // Size rejection precedes text decoding and must not modify an existing
    // file during edit or while preserving its original encoding for write.
    const std::string oversized(5U, static_cast<char>(0xff));
    test_fs::write_file_bytes(file, oversized);
    for (unsigned action = 0U; action < 3U; ++action) {
        bool limited = false;
        try {
            if (action == 0U)
                read_file_text(paths, settings, read);
            else if (action == 1U)
                edit_file_text(paths, settings, edit);
            else
                write_file_text(paths, settings, write);
        } catch (const FileFailure& error) {
            limited = error.code == FileRpcCode::TooLarge;
        }
        TEST_ASSERT(limited);
        TEST_ASSERT(test_fs::read_file_bytes(file) == oversized);
    }
    test_fs::remove_all(root);
}
