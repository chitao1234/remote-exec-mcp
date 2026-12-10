#pragma once

#include "test_file_ops.h"

#include <string>

#include "policy/file_ops.h"
#include "rpc/file_request_utils.h"
#include "runtime/route_context.h"
#include "test_assert.h"
#include "test_filesystem.h"
#include "test_text_encoding.h"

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
    read.max_bytes = 128U;
    const auto initial = read_file_text(paths, settings, read);
    TEST_ASSERT_EQ((initial.lines_returned), (1U));
    TEST_ASSERT(initial.has_total_lines && initial.total_lines == 1U && initial.eof);

    auto missing = read;
    missing.path = "missing.txt";
    bool missing_failed = false;
    try {
        (void)read_file_text(paths, settings, missing);
    } catch (const FileFailure& error) {
        missing_failed = error.code == remote_exec::contract::RpcErrorCode::FileMissing;
        TEST_ASSERT_NE((std::string(error.what()).find("missing.txt")), (std::string::npos));
        TEST_ASSERT_NE((std::string(error.what()).find("errno")), (std::string::npos));
        TEST_ASSERT_EQ((error.path), ((root / "missing.txt").string()));
    }
    TEST_ASSERT(missing_failed);

    FileEditRequestSpec edit;
    edit.path = read.path;
    edit.old_string = "abc";
    edit.new_string = "def";
    edit.replace_all = false;
    edit.max_bytes = 4U;
    TEST_ASSERT_EQ((edit_file_text(paths, settings, edit).replacements), (1U));
    TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), ("def\n"));

    FileWriteRequestSpec write;
    write.path = read.path;
    write.content = "new\n";
    write.max_bytes = 4U;
    TEST_ASSERT(!write_file_text(paths, settings, write).created);
    TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), (write.content));

#ifdef REMOTE_EXEC_CPP_HAS_TEXT_ENCODING
    TextDecodeSettings explicit_encoding_settings;
    DetectedTextEncoding shift_jis;
    TEST_ASSERT(text_encoding_from_label("Shift_JIS", &shift_jis));
    FileWriteRequestSpec explicit_write;
    explicit_write.path = "explicit.txt";
    explicit_write.content = "日本語\n";
    explicit_write.max_bytes = 128U;
    explicit_write.encoding = "Shift_JIS";
    TEST_ASSERT(write_file_text(paths, explicit_encoding_settings, explicit_write).created);
    TEST_ASSERT_EQ(
        (test_fs::read_file_bytes(root / "explicit.txt")),
        (encode_text(shift_jis, explicit_write.content))
    );
    FileReadRequestSpec explicit_read = read;
    explicit_read.path = explicit_write.path;
    explicit_read.encoding = "Shift_JIS";
    TEST_ASSERT_EQ(
        (read_file_text(paths, explicit_encoding_settings, explicit_read).output),
        ("1: 日本語\n\n(EOF reached, file has 1 lines)")
    );
    FileEditRequestSpec explicit_edit;
    explicit_edit.path = explicit_write.path;
    explicit_edit.old_string = "日本語";
    explicit_edit.new_string = "漢字";
    explicit_edit.replace_all = false;
    explicit_edit.max_bytes = 128U;
    explicit_edit.encoding = "Shift_JIS";
    TEST_ASSERT_EQ(
        (edit_file_text(paths, explicit_encoding_settings, explicit_edit).replacements),
        (1U)
    );
    TEST_ASSERT_EQ(
        (test_fs::read_file_bytes(root / "explicit.txt")),
        (encode_text(shift_jis, "漢字\n"))
    );
    bool unsupported_encoding_rejected = false;
    try {
        explicit_write.encoding = "UTF-32";
        (void)write_file_text(paths, explicit_encoding_settings, explicit_write);
    } catch (const FileFailure& error) {
        unsupported_encoding_rejected =
            error.code == remote_exec::contract::RpcErrorCode::BadRequest;
    }
    TEST_ASSERT(unsupported_encoding_rejected);
#endif

    const std::string oversized(5U, static_cast<char>(0xff));
    test_fs::write_file_bytes(file, oversized);
    bool edit_limited = false;
    try {
        edit_file_text(paths, settings, edit);
    } catch (const FileFailure& error) {
        edit_limited = error.code == remote_exec::contract::RpcErrorCode::FileTooLarge;
    }
    TEST_ASSERT(edit_limited);
    TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), (oversized));
    TEST_ASSERT(!write_file_text(paths, settings, write).created);
    TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), (write.content));

    // Skipping a source line does not retain it or apply the formatted-output
    // budget to its bytes. A selected range stops before validating its suffix.
    {
        ScopedFile source(test_fs::open_file(file, "wb"));
        TEST_ASSERT(source.valid());
        const std::string block(16U * 1024U, 'x');
        TEST_ASSERT_EQ((std::fwrite(block.data(), 1U, block.size(), source.get())), (block.size()));
        TEST_ASSERT_EQ(
            (std::fwrite(block.data(), 1U, block.size() - 1U, source.get())),
            (block.size() - 1U)
        );
        const char selected[] = "\xf0\x9f\x99\x82\nselected\r\n";
        TEST_ASSERT_EQ(
            (std::fwrite(selected, 1U, sizeof(selected) - 1U, source.get())),
            (sizeof(selected) - 1U)
        );
        const std::string suffix(16U * 1024U, 'z');
        for (unsigned i = 0U; i < 128U; ++i)
            TEST_ASSERT_EQ(
                (std::fwrite(suffix.data(), 1U, suffix.size(), source.get())),
                (suffix.size())
            );
        TEST_ASSERT_NE((std::fputc(0xff, source.get())), (EOF));
        TEST_ASSERT_EQ((source.close()), (0));
    }
    read.has_offset = true;
    read.offset = 2U;
    read.limit = 1U;
    const auto selected = read_file_text(paths, settings, read);
    TEST_ASSERT_EQ((selected.output), ("2: selected\n\n(showing lines 2-2; total lines unknown)"));
    TEST_ASSERT(!selected.has_total_lines && !selected.eof);

    read.offset = 1U;
    bool limited = false;
    try {
        read_file_text(paths, settings, read);
    } catch (const FileFailure& error) {
        limited = error.code == remote_exec::contract::RpcErrorCode::FileTooLarge;
    }
    TEST_ASSERT(limited);

    test_fs::write_file_bytes(file, "a\r\nb");
    read.offset = 2U;
    const auto last = read_file_text(paths, settings, read);
    TEST_ASSERT_EQ((last.output), ("2: b\n\n(EOF reached, file has 2 lines)"));
    TEST_ASSERT(last.has_total_lines && last.total_lines == 2U && last.eof);

    // The selected CRLF crosses the read boundary, and the undecodable
    // suffix shares the next block with the selected newline.
    test_fs::write_file_bytes(file, std::string(32U * 1024U - 4U, 'x') + "\nab\r\n\xff");
    const auto split = read_file_text(paths, settings, read);
    TEST_ASSERT_EQ((split.output), ("2: ab\n\n(showing lines 2-2; total lines unknown)"));
    TEST_ASSERT(!split.eof);
    auto tail = read;
    tail.offset = 3U;
    bool malformed_tail = false;
    try {
        read_file_text(paths, settings, tail);
    } catch (const FileFailure& error) {
        malformed_tail = error.code == remote_exec::contract::RpcErrorCode::FileDecodeFailed;
    }
    TEST_ASSERT(malformed_tail);

    // The UTF-16 decoder retains byte order and surrogate state across the
    // same native read boundary used for UTF-8.
    std::string utf16("\xff\xfe", 2U);
    utf16.reserve(32U * 1024U + 26U);
    for (std::size_t i = 0U; i < 16U * 1024U - 2U; ++i) {
        utf16.push_back('x');
        utf16.push_back('\0');
    }
    utf16.append("\x3d\xd8\x42\xde", 4U);
    for (const char byte : std::string("\r\nselected\r\n")) {
        utf16.push_back(byte);
        utf16.push_back('\0');
    }
    test_fs::write_file_bytes(file, utf16);
    TextDecodeSettings autodetect;
    autodetect.allow_encoding_autodetect = true;
    const auto wide = read_file_text(paths, autodetect, read);
    TEST_ASSERT_EQ((wide.output), ("2: selected\n\n(EOF reached, file has 2 lines)"));
    TEST_ASSERT(wide.has_total_lines && wide.total_lines == 2U);

    // Fixed UTF-8 overwrite discards old bytes without decoding them. When
    // autodetection is enabled, invalid source text still rejects the write.
    const std::string binary("\xff\xfe\0\0\0\0", 6U);
    test_fs::write_file_bytes(file, binary);
    auto fixed_utf8 = open_file_write(paths, settings, "bounded.txt", 128U, 2U);
    fixed_utf8->write("ok", 2U);
    fixed_utf8->finish();
    TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), ("ok"));

    test_fs::write_file_bytes(file, binary);
    TextDecodeSettings autodetect_invalid;
    autodetect_invalid.allow_encoding_autodetect = true;
    bool rejected = false;
    try {
        open_file_write(paths, autodetect_invalid, "bounded.txt", 128U, 1U);
    } catch (const FileFailure& error) {
        rejected = error.code == remote_exec::contract::RpcErrorCode::FileDecodeFailed;
    }
    TEST_ASSERT(rejected);
    TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), (binary));

    {
        auto encoding = TextFile::from_bytes(
                            std::string(
                                "\xff\xfe"
                                "x\0",
                                4U
                            ),
                            true
        )
                            .encoding();
        encoding.bom.clear();
        auto source = encode_text(encoding, "first café\n" + std::string(512U * 1024U, 'x') + "\n");
        source.push_back('x');
        test_fs::write_file_bytes(file, source);
        auto page_request = read;
        page_request.offset = 1U;
        page_request.limit = 1U;
        const auto page = read_file_text(paths, autodetect, page_request);
        TEST_ASSERT(page.output.find("1: first café\n") == 0U);
        page_request.offset = 3U;
        bool rejected = false;
        try {
            read_file_text(paths, autodetect, page_request);
        } catch (const FileFailure& error) {
            rejected = error.code == remote_exec::contract::RpcErrorCode::FileDecodeFailed;
        }
        TEST_ASSERT(rejected);

        FileEditRequestSpec mutate;
        mutate.path = "bounded.txt";
        mutate.old_string = "first";
        mutate.new_string = "changed";
        mutate.max_bytes = 4U * 1024U * 1024U;
        rejected = false;
        try {
            edit_file_text(paths, autodetect, mutate);
        } catch (const FileFailure& error) {
            rejected = error.code == remote_exec::contract::RpcErrorCode::FileDecodeFailed;
        }
        TEST_ASSERT(rejected);
        TEST_ASSERT(test_fs::read_file_bytes(file) == source);

        const std::string replacement = "replacement\n";
        FileWriteRequestSpec overwrite;
        overwrite.path = "bounded.txt";
        overwrite.content = replacement;
        overwrite.max_bytes = 128U;
        write_file_text(paths, autodetect, overwrite);
        TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), (encode_text(encoding, replacement)));
    }

#ifdef REMOTE_EXEC_CPP_HAS_TEXT_ENCODING
    // The source greatly exceeds the requested page. A Shift_JIS character
    // straddles the 32 KiB decoder input boundary (the ASCII prefix shifts the
    // two-byte pairs), and the selected line is near EOF of the long source.
    const std::string japanese(
        "\x89\xbf\x8a\x69\x82\xf0\x94\xbd\x89\x66\x82\xb5\x82\xdc\x82\xb7\x81\x42",
        18U
    );
    const std::size_t legacy_repetitions = 128U * 1024U;
    const char legacy_tail[] = "\nselected\n";
    const std::size_t legacy_size =
        1U + legacy_repetitions * japanese.size() + sizeof(legacy_tail) - 1U;
    {
        ScopedFile source(test_fs::open_file(file, "wb"));
        TEST_ASSERT(source.valid());
        TEST_ASSERT_NE((std::fputc('a', source.get())), (EOF));
        std::string block;
        const std::size_t repetitions_per_block = 512U;
        block.reserve(repetitions_per_block * japanese.size());
        for (std::size_t i = 0U; i < repetitions_per_block; ++i)
            block += japanese;
        for (std::size_t i = 0U; i < legacy_repetitions / repetitions_per_block; ++i)
            TEST_ASSERT_EQ(
                (std::fwrite(block.data(), 1U, block.size(), source.get())),
                (block.size())
            );
        TEST_ASSERT_EQ(
            (std::fwrite(legacy_tail, 1U, sizeof(legacy_tail) - 1U, source.get())),
            (sizeof(legacy_tail) - 1U)
        );
        TEST_ASSERT_EQ((source.close()), (0));
    }
    read.offset = 2U;
    read.limit = 1U;
    read.max_bytes = 128U;
    const auto legacy_page = read_file_text(paths, autodetect, read);
    TEST_ASSERT_EQ((legacy_page.output), ("2: selected\n\n(EOF reached, file has 2 lines)"));
    TEST_ASSERT(legacy_page.has_total_lines && legacy_page.total_lines == 2U && legacy_page.eof);

    bool legacy_rejected = false;
    try {
        read_file_text(paths, settings, read);
    } catch (const FileFailure& error) {
        legacy_rejected = error.code == remote_exec::contract::RpcErrorCode::FileDecodeFailed;
    }
    TEST_ASSERT(legacy_rejected);
    const std::string updated("価格を更新します。\n");
    auto legacy_write =
        open_file_write(paths, autodetect, "bounded.txt", legacy_size, updated.size());
    legacy_write->write(updated.data(), 8U); // Deliberately splits a UTF-8 character.
    legacy_write->write(updated.data() + 8U, updated.size() - 8U);
    const auto legacy_done = legacy_write->finish();
    TEST_ASSERT(!legacy_done.created && legacy_done.line_count == 1U);
    const auto rewritten = test_fs::read_file_bytes(file);
    TEST_ASSERT_EQ(
        (rewritten),
        ("\x89\xbf\x8a\x69\x82\xf0\x8d\x58\x90\x56\x82\xb5\x82\xdc\x82\xb7\x81\x42\n")
    );
    TEST_ASSERT_EQ((TextFile::from_bytes(rewritten, true).text()), (updated));

    // Reusing that encoding cannot silently substitute an unrepresentable
    // replacement. The write is allowed to leave its actual partial prefix.
    auto unrepresentable = open_file_write(paths, autodetect, "bounded.txt", 128U, 4U);
    bool encode_rejected = false;
    try {
        unrepresentable->write("\xf0\x9f\x99\x82", 4U);
        unrepresentable->finish();
    } catch (const FileFailure& error) {
        encode_rejected = error.code == remote_exec::contract::RpcErrorCode::FileWriteFailed;
        TEST_ASSERT_NE(
            (std::string(error.what()).find("cannot be represented")),
            (std::string::npos)
        );
        TEST_ASSERT_NE((std::string(error.what()).find("bounded.txt")), (std::string::npos));
    }
    TEST_ASSERT(encode_rejected);
    unrepresentable.reset();

    // An edit has its complete replacement already: reject an unrepresentable
    // new string before opening the target, without re-encoding the source.
    test_fs::write_file_bytes(file, rewritten);
    edit.old_string = "価格";
    edit.new_string = "価格\xf0\x9f\x99\x82";
    edit.replace_all = true;
    edit.max_bytes = 128U;
    bool edit_rejected = false;
    try {
        edit_file_text(paths, autodetect, edit);
    } catch (const FileFailure& error) {
        edit_rejected = error.code == remote_exec::contract::RpcErrorCode::FileWriteFailed;
    }
    TEST_ASSERT(edit_rejected);
    TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), (rewritten));
#endif

    // Split UTF-8 input is validated and encoded incrementally.
    test_fs::remove_all(file);
    auto destination = open_file_write(paths, settings, "bounded.txt", 128U, 8U);
    destination->write("a\xf0\x9f", 3U);
    destination->write("\x99\x82\nb\n", 5U);
    const auto written = destination->finish();
    TEST_ASSERT(written.created && written.line_count == 2U);
    TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), ("a\xf0\x9f\x99\x82\nb\n"));

    test_fs::write_file_bytes(file, "aaaa\n");
    edit.old_string = "a";
    edit.new_string = "aa";
    edit.replace_all = true;
    edit.max_bytes = 128U;
    TEST_ASSERT_EQ((edit_file_text(paths, settings, edit).replacements), (4U));
    TEST_ASSERT_EQ((test_fs::read_file_bytes(file)), ("aaaaaaaa\n"));
    test_fs::remove_all(root);
}
