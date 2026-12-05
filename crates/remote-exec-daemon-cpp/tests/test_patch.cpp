#include "platform/platform_macro.h"
#include "test_assert.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "core/encoding_detect.h"
#include "core/text_file.h"
#include "patch/patch_engine.h"
#include "test_allocation.h"
#include "test_filesystem.h"
#include "test_patch_codecs.h"

namespace fs = test_fs;

static std::string read_text(const fs::path& path) {
    return fs::read_file_bytes(path);
}

static void write_text(const fs::path& path, const std::string& value) {
    fs::write_file_bytes(path, value);
}

// Keep large fixtures and their expected bytes out of the live heap while the
// patch implementation owns its source. These helpers still check every byte.
static void write_repeated_text(
    const fs::path& path,
    const std::string& prefix,
    char fill,
    std::size_t count,
    const std::string& suffix
) {
    ScopedFile file(fs::open_file(path, "wb"));
    TEST_ASSERT(file.valid());
    TEST_ASSERT_EQ((std::fwrite(prefix.data(), 1U, prefix.size(), file.get())), (prefix.size()));
    char buffer[8192];
    std::fill(buffer, buffer + sizeof(buffer), fill);
    while (count) {
        const auto size = std::min<std::size_t>(count, sizeof(buffer));
        TEST_ASSERT_EQ((std::fwrite(buffer, 1U, size, file.get())), (size));
        count -= size;
    }
    TEST_ASSERT_EQ((std::fwrite(suffix.data(), 1U, suffix.size(), file.get())), (suffix.size()));
    TEST_ASSERT_EQ((std::fflush(file.get())), (0));
}

static void assert_file_part(FILE* file, const std::string& expected) {
    char buffer[8192];
    for (std::size_t offset = 0U; offset < expected.size();) {
        const auto size = std::min<std::size_t>(expected.size() - offset, sizeof(buffer));
        TEST_ASSERT_EQ((std::fread(buffer, 1U, size, file)), (size));
        TEST_ASSERT_EQ((std::memcmp(buffer, expected.data() + offset, size)), (0));
        offset += size;
    }
}

static void assert_file_repeated(FILE* file, char fill, std::size_t count) {
    char buffer[8192];
    while (count) {
        const auto size = std::min<std::size_t>(count, sizeof(buffer));
        TEST_ASSERT_EQ((std::fread(buffer, 1U, size, file)), (size));
        TEST_ASSERT_EQ(
            (std::find_if(buffer, buffer + size, [fill](char byte) { return byte != fill; })),
            (buffer + size)
        );
        count -= size;
    }
}

static void assert_file_end(FILE* file) {
    TEST_ASSERT_EQ((std::fgetc(file)), (EOF));
    TEST_ASSERT(!std::ferror(file));
}

static void assert_repeated_text(
    const fs::path& path,
    const std::string& prefix,
    char fill,
    std::size_t count,
    const std::string& suffix
) {
    ScopedFile file(fs::open_file(path, "rb"));
    TEST_ASSERT(file.valid());
    assert_file_part(file.get(), prefix);
    assert_file_repeated(file.get(), fill, count);
    assert_file_part(file.get(), suffix);
    assert_file_end(file.get());
}

static void expect_patch_failure(const fs::path& root, const std::string& patch) {
    bool threw = false;
    try {
        (void)apply_patch(root.string(), patch);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    TEST_ASSERT(threw);
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
static void test_encoding_probe_preserves_native_read_failures() {
    int handles[2];
    TEST_ASSERT_EQ((::pipe(handles)), (0));
    ::close(handles[1]);
    FILE* input = ::fdopen(handles[0], "rb");
    TEST_ASSERT(input);
    std::string failure;
    try {
        (void)probe_file_encoding(input, true, 1024U);
    } catch (const TextFileError& error) {
        TEST_ASSERT_EQ((error.kind()), (TextFileError::READ_FAILED));
        failure = error.what();
    }
    std::fclose(input);
    TEST_ASSERT_NE((failure.find("fseek text file")), (std::string::npos));
    TEST_ASSERT_NE((failure.find("errno")), (std::string::npos));

    const auto root = fs::unique_test_root("cpp-encoding-read-error");
    fs::create_directories(root);
    const auto path = (root / "writeonly").string();
    FILE* output = std::fopen(path.c_str(), "wb");
    TEST_ASSERT(output);
    failure.clear();
    try {
        (void)probe_file_encoding(output, true, 1024U);
    } catch (const TextFileError& error) {
        TEST_ASSERT_EQ((error.kind()), (TextFileError::READ_FAILED));
        failure = error.what();
    }
    std::fclose(output);
    TEST_ASSERT_NE((failure.find("fread text file")), (std::string::npos));
    TEST_ASSERT_NE((failure.find("errno")), (std::string::npos));
    fs::remove_all(root);
}
#endif

static void assert_text_ownership_and_chunk_encoding() {
    std::string input(256U * 1024U, 'x');
    input += "🙂";
    const auto allocation = input.data();
    auto file = TextFile::from_bytes(std::move(input), true);
    TEST_ASSERT_EQ((file.text().data()), (allocation));
    const auto encoding = file.encoding();
    auto text = file.take_text();
    TEST_ASSERT_EQ((text.data()), (allocation));
    std::size_t emitted = 0U;
    encode_text_span(encoding, text.data(), text.size(), [&](const char* bytes, std::size_t size) {
        TEST_ASSERT_EQ((bytes), (allocation));
        emitted += size;
    });
    TEST_ASSERT_EQ((emitted), (text.size()));

    // A descriptor survives independently of the decoded file. Chunks cross
    // the encoder's scratch boundary immediately before a four-byte character.
    const auto utf16 = TextFile::from_bytes(
                           std::string(
                               "\xff\xfe"
                               "a\0",
                               4U
                           ),
                           true
    )
                           .encoding();
    const auto unicode = std::string(32U * 1024U - 1U, 'a') + "🙂中tail";
    std::string encoded = utf16.bom;
    std::size_t largest = 0U;
    encode_text_span(
        utf16,
        unicode.data(),
        unicode.size(),
        [&](const char* bytes, std::size_t size) {
            largest = std::max(largest, size);
            encoded.append(bytes, size);
        }
    );
    TEST_ASSERT_EQ((encoded), (encode_text(utf16, unicode)));
    TEST_ASSERT(largest <= 64U * 1024U);
    TEST_ASSERT_EQ((TextFile::from_bytes(std::move(encoded), true).text()), (unicode));
}

static void assert_incremental_text_decoder(
    DetectedTextEncoding encoding,
    const std::string& text
) {
    const auto raw = encode_text(encoding, text);
    for (std::size_t split = 0U; split <= raw.size(); ++split) {
        TextDecoder decoder(encoding, true);
        std::string decoded;
        const auto emit = [&](const char* bytes, std::size_t count) {
            decoded.append(bytes, count);
        };
        decoder.feed(raw.data(), split, false, emit);
        decoder.feed(raw.data() + split, raw.size() - split, true, emit);
        TEST_ASSERT_EQ((decoded), (text));
    }
    TextDecoder bytes(encoding, true);
    std::string decoded;
    for (const auto byte : raw)
        bytes.feed(&byte, 1U, false, [&](const char* data, std::size_t size) {
            decoded.append(data, size);
        });
    bytes.feed(nullptr, 0U, true, [&](const char*, std::size_t) {});
    TEST_ASSERT_EQ((decoded), (text));
}

static void assert_streaming_encoding_detection(const fs::path& root) {
    assert_incremental_text_decoder(DetectedTextEncoding(), "texté🙂\n");
    const auto utf16le = TextFile::from_bytes(
                             std::string(
                                 "\xff\xfe"
                                 "a\0",
                                 4U
                             ),
                             true
    )
                             .encoding();
    const auto utf16be = TextFile::from_bytes(std::string("\xfe\xff\0a", 4U), true).encoding();
    assert_incremental_text_decoder(utf16le, "é🙂text\n");
    assert_incremental_text_decoder(utf16be, "é🙂text\n");
    const auto path = root / "encoding-probe.txt";
    const auto expected = std::string(32U * 1024U - 1U, 'a') + "🙂tail\n";
    const auto raw = encode_text(utf16le, expected);
    write_text(path, raw);
    ScopedFile file(fs::open_file(path, "rb"));
    TEST_ASSERT(file.valid());
    TEST_ASSERT_EQ((std::fseek(file.get(), 3L, SEEK_SET)), (0));
    const auto found = probe_file_encoding(file.get(), true, raw.size());
    TEST_ASSERT(found.kind_id == utf16le.kind_id && found.bom == utf16le.bom);
    TEST_ASSERT_EQ((std::ftell(file.get())), (0L));
    bool limited = false;
    try {
        probe_file_encoding(file.get(), false, raw.size() - 1U);
    } catch (const TextFileError& error) {
        limited = error.kind() == TextFileError::TOO_LARGE;
    }
    TEST_ASSERT(limited && std::ftell(file.get()) == 0L);
    bool rejected = false;
    try {
        probe_file_encoding(file.get(), false, raw.size());
    } catch (const TextFileError& error) {
        rejected = error.kind() == TextFileError::DECODE_FAILED;
    }
    TEST_ASSERT(rejected && std::ftell(file.get()) == 0L);
    file.close();
    write_text(path, std::string("\xff\xfe\0\0\xe9\0", 6U));
    file.reset(fs::open_file(path, "rb"));
    rejected = false;
    try {
        probe_file_encoding(file.get(), true, 100U);
    } catch (const TextFileError& error) {
        rejected = error.kind() == TextFileError::BINARY;
    }
    TEST_ASSERT(rejected);
    file.close();

    const auto replacement_name = fs::name_string("replace-encoded.txt");
    const auto replacement_path = root / replacement_name;
    const auto sample = encode_text(utf16le, std::string(512U * 1024U - 2U, 'x') + "🙂");
    write_repeated_text(replacement_path, sample, '\0', 16U * 1024U * 1024U, "x");
    PatchApplyOptions options;
    options.allow_encoding_autodetect = true;
    apply_patch_with_options(
        root.string(),
        "*** Begin Patch\n*** Add File: " + replacement_name + "\n+replacement\n*** End Patch\n",
        nullptr,
        std::string(),
        options
    );
    TEST_ASSERT_EQ(
        (fs::read_file_bytes(replacement_path)),
        (encode_text(utf16le, "replacement\n"))
    );

#ifdef REMOTE_EXEC_CPP_HAS_TEXT_ENCODING
    for (const char* label : {"GBK", "GB2312"}) {
        LegacyEncoding encoding;
        TEST_ASSERT(legacy_encoding_from_label(label, &encoding));
        TEST_ASSERT_EQ((encoding.id), (LEGACY_ENCODING_GB18030));
        std::string encoded;
        TEST_ASSERT(legacy_encoding_encode(encoding, "中文🙂", &encoded));
        std::string decoded;
        TEST_ASSERT(legacy_encoding_decode(encoding, encoded, &decoded));
        TEST_ASSERT_EQ((decoded), ("中文🙂"));
    }

    LegacyEncoding big5;
    TEST_ASSERT(legacy_encoding_from_label("BIG5", &big5));
    std::string big5_encoded;
    TEST_ASSERT(legacy_encoding_encode(big5, "\xE7\xB3\x8E", &big5_encoded));
    TEST_ASSERT_EQ((big5_encoded), (std::string("\xA2\x61", 2U)));
    std::string big5_decoded;
    TEST_ASSERT(legacy_encoding_decode(big5, big5_encoded, &big5_decoded));
    TEST_ASSERT_EQ((big5_decoded), ("\xE7\xB3\x8E"));
    TEST_ASSERT(legacy_encoding_decode(big5, std::string("\x87\x40", 2U), &big5_decoded));
    TEST_ASSERT_EQ((big5_decoded), ("\xE4\x8F\xB0"));
    TEST_ASSERT(!legacy_encoding_encode(big5, "\xE4\x8F\xB0", &big5_encoded));

    LegacyEncoding iso2022_jp;
    TEST_ASSERT(legacy_encoding_from_label("ISO-2022-JP", &iso2022_jp));
    const std::string iso_text = "日本語と\\円記号¥です。\n";
    std::string iso_bytes;
    TEST_ASSERT(legacy_encoding_encode(iso2022_jp, iso_text, &iso_bytes));
    TEST_ASSERT_NE((iso_bytes.find("\x1b$B")), (std::string::npos));
    std::string decoded_iso;
    TEST_ASSERT(legacy_encoding_decode(iso2022_jp, iso_bytes, &decoded_iso));
    TEST_ASSERT_EQ((decoded_iso), (iso_text));
    TextFile decoded_file = TextFile::from_bytes(iso_bytes, true);
    TEST_ASSERT_EQ((decoded_file.text()), (iso_text));
    TEST_ASSERT_EQ((decoded_file.encoding().legacy.id), (LEGACY_ENCODING_ISO_2022_JP));
    std::string expected_update;
    TEST_ASSERT(legacy_encoding_encode(iso2022_jp, "更新\n", &expected_update));
    TEST_ASSERT_EQ((encode_text(decoded_file.encoding(), "更新\n")), (expected_update));

    DetectedTextEncoding iso_encoding;
    iso_encoding.kind_id = 3U;
    iso_encoding.legacy = iso2022_jp;
    TextEncoder segmented_iso(iso_encoding);
    std::string segmented_bytes;
    const auto collect_iso = [&](const char* data, std::size_t size) {
        segmented_bytes.append(data, size);
    };
    segmented_iso.feed("日", std::strlen("日"), collect_iso);
    segmented_iso.feed("本語", std::strlen("本語"), collect_iso);
    segmented_iso.feed("\\円\n", std::strlen("\\円\n"), collect_iso);
    segmented_iso.finish(collect_iso);
    std::string segmented_text;
    TEST_ASSERT(legacy_encoding_decode(iso2022_jp, segmented_bytes, &segmented_text));
    TEST_ASSERT_EQ((segmented_text), ("日本語\\円\n"));

    TextDecoder split_iso(iso_encoding, true);
    std::string split_decoded;
    for (std::size_t i = 0U; i < iso_bytes.size(); ++i)
        split_iso.feed(
            &iso_bytes[i],
            1U,
            i + 1U == iso_bytes.size(),
            [&](const char* data, std::size_t size) { split_decoded.append(data, size); }
        );
    TEST_ASSERT_EQ((split_decoded), (iso_text));

    std::string long_iso(32U * 1024U - 1U, 'x');
    long_iso += "日本語。\n";
    const auto long_iso_bytes = encode_text(iso_encoding, long_iso);
    write_text(path, long_iso_bytes);
    file.reset(fs::open_file(path, "rb"));
    TEST_ASSERT(file.valid());
    const auto detected_iso = probe_file_encoding(file.get(), true, long_iso_bytes.size());
    TEST_ASSERT_EQ((detected_iso.kind_id), (3U));
    TEST_ASSERT_EQ((detected_iso.legacy.id), (LEGACY_ENCODING_ISO_2022_JP));
    TEST_ASSERT_EQ((std::ftell(file.get())), (0L));
    file.close();

    const std::pair<const char*, const char*> samples[] = {
        {"SHIFT_JIS", "日本語ｱ\n"},
        {"EUC-JP", "日本語ｱ\n"},
        {"GB18030", "中文🙂€\n"},
        {"BIG5", "中文\n"},
        {"EUC-KR", "한글\n"},
        {"WINDOWS-1252", "café€\n"},
    };
    for (const auto& sample : samples) {
        DetectedTextEncoding encoding;
        encoding.kind_id = 3U;
        TEST_ASSERT(legacy_encoding_from_label(sample.first, &encoding.legacy));
        assert_incremental_text_decoder(encoding, sample.second);
    }
    // Shift_JIS's 0x80 is a complete single-byte character, not a lead byte.
    // Put it immediately before a two-byte lead at the internal block edge.
    DetectedTextEncoding sjis;
    sjis.kind_id = 3U;
    TEST_ASSERT(legacy_encoding_from_label("SHIFT_JIS", &sjis.legacy));
    const auto edge = std::string(32U * 1024U - 2U, 'x') + "\x80\x82\xa0";
    std::string decoded_edge;
    TEST_ASSERT(legacy_encoding_decode(sjis.legacy, edge, &decoded_edge));
    TextDecoder edge_decoder(sjis);
    std::string actual;
    edge_decoder.feed(edge.data(), edge.size(), true, [&](const char* data, std::size_t size) {
        actual.append(data, size);
    });
    TEST_ASSERT_EQ((actual), (decoded_edge));
    // GB18030 has two byte encodings of the euro sign. Decoding succeeds, but
    // exact round-trip must reject the noncanonical bytes instead of rewriting.
    DetectedTextEncoding gb;
    gb.kind_id = 3U;
    TEST_ASSERT(legacy_encoding_from_label("GB18030", &gb.legacy));
    TextDecoder roundtrip(gb, true);
    rejected = false;
    try {
        roundtrip.feed("\xa2\xe3", 2U, true, [](const char*, std::size_t) {});
    } catch (const TextFileError& error) {
        rejected = error.kind() == TextFileError::DECODE_FAILED;
    }
    TEST_ASSERT(rejected);
#endif
}

static void assert_lazy_patch_lines(const fs::path& root) {
    const std::size_t line_count = 64U * 1024U;
    const auto path = root / "many-lines.txt";
    // Allocation checks catch per-line ownership and indexes without requiring
    // millions of lines on memory-constrained hosts. Fixed I/O batches and the
    // source allocation fit comfortably within these budgets.
    write_repeated_text(path, "", '\n', line_count, "");
    const auto patch = "*** Begin Patch\n*** Update File: " + fs::name_string("many-lines.txt")
                       + "\n@@\n-\n-\n+\n*** End Patch\n";
    {
        allocation_probe::Capture capture(1U);
        apply_patch(root.string(), patch);
        TEST_ASSERT(allocation_probe::largest <= 128U * 1024U);
        TEST_ASSERT(allocation_probe::matching <= 1024U);
    }
    assert_repeated_text(path, "", '\n', line_count - 1U, "");

    const auto context_path = root / "many-context-lines.txt";
    write_repeated_text(context_path, "", '\n', line_count, "");
    const auto context = std::string(line_count / 2U, '\n');
    const auto context_patch =
        "*** Begin Patch\n*** Update File: " + fs::name_string("many-context-lines.txt") + "\n@@\n"
        + context + "+middle\n*** End Patch\n";
    {
        allocation_probe::Capture capture(1U);
        apply_patch(root.string(), context_patch);
        TEST_ASSERT(allocation_probe::largest <= 128U * 1024U);
        TEST_ASSERT(allocation_probe::matching <= 1024U);
    }
    {
        ScopedFile file(fs::open_file(context_path, "rb"));
        TEST_ASSERT(file.valid());
        assert_file_repeated(file.get(), '\n', context.size());
        assert_file_part(file.get(), "middle\n");
        assert_file_repeated(file.get(), '\n', context.size());
        assert_file_end(file.get());
    }

    write_text(root / "hunk-after-change.txt", "before\nold\ntail\n");
    apply_patch(
        root.string(),
        "*** Begin Patch\n*** Update File: " + fs::name_string("hunk-after-change.txt")
            + "\n@@\n-old\n+first\n+second\n@@ "
              "tail\n+inserted\n*** End Patch\n"
    );
    TEST_ASSERT_EQ(
        (read_text(root / "hunk-after-change.txt")),
        ("before\nfirst\nsecond\ninserted\ntail\n")
    );
}

static void assert_borrowed_patch_control_lines(const fs::path& root) {
    const std::string long_line(1024U * 1024U, 'x');
    {
        const auto add_patch =
            "*** Begin Patch\n*** Add File: " + fs::name_string("long-added-line.txt") + "\n+"
            + long_line + "\n*** End Patch\n";
        allocation_probe::Capture capture;
        apply_patch(root.string(), add_patch);
        // The request was built before capture. Parsing, preflight and streamed
        // Add output need no line-sized copy; leave room for fixed I/O batches.
        TEST_ASSERT(allocation_probe::largest <= 128U * 1024U);
    }
    assert_repeated_text(root / "long-added-line.txt", "", 'x', long_line.size(), "\n");

    // The first hunk may start with a body line instead of @@. Its full length
    // must not become a temporary owning structural/header string.
    write_repeated_text(root / "long-implicit-line.txt", "", 'x', long_line.size(), "\n");
    apply_patch(
        root.string(),
        "*** Begin Patch\n*** Update File: " + fs::name_string("long-implicit-line.txt") + "\n-"
            + long_line + "\n+replacement\n*** End Patch\n"
    );
    TEST_ASSERT_EQ((read_text(root / "long-implicit-line.txt")), ("replacement\n"));

    // All existing non-newline Unicode whitespace classes remain accepted
    // around control lines. Content after +/- is preserved verbatim.
    const std::string whitespace = "\t\v\f\r \xc2\x85\xc2\xa0\xe1\x9a\x80"
                                   "\xe2\x80\x80\xe2\x80\x81\xe2\x80\x82\xe2\x80\x83\xe2\x80\x84"
                                   "\xe2\x80\x85\xe2\x80\x86\xe2\x80\x87\xe2\x80\x88\xe2\x80\x89"
                                   "\xe2\x80\x8a\xe2\x80\xa8\xe2\x80\xa9\xe2\x80\xaf\xe2\x81\x9f"
                                   "\xe3\x80\x80";
    write_text(root / "unicode-control-old.txt", "keep\nold\n");
    const auto literal = whitespace + "*** End Patch" + whitespace;
    const auto patch =
        whitespace + "*** Begin Patch" + whitespace + "\n" + whitespace + "*** Environment ID:"
        + whitespace + "borrowed-environment" + whitespace + "\n" + whitespace
        + "*** Update File: " + fs::name_string("unicode-control-old.txt") + "" + whitespace + "\n"
        + whitespace + "*** Move to: " + fs::name_string("unicode-control-new.txt") + ""
        + whitespace + "\n" + whitespace + "@@ keep" + whitespace + "\n-old\n+new\n" + whitespace
        + "*** End of File" + whitespace + "\n" + whitespace + "\n" + whitespace
        + "*** Add File: " + fs::name_string("unicode-content.txt") + "" + whitespace + "\n+"
        + literal + "\n" + whitespace + "*** End Patch" + whitespace + "\n";
    const auto result = apply_patch(root.string(), patch);
    TEST_ASSERT_EQ((result.environment_id), ("borrowed-environment"));
    TEST_ASSERT(!fs::exists(root / "unicode-control-old.txt"));
    TEST_ASSERT_EQ((read_text(root / "unicode-control-new.txt")), ("keep\nnew\n"));
    TEST_ASSERT_EQ((read_text(root / "unicode-content.txt")), (literal + "\n"));

    expect_patch_failure(
        root,
        "\xe2\x80\x8b*** Begin Patch\n*** Add File: " + fs::name_string("zero-width-header.txt")
            + "\n+x\n*** End Patch\n"
    );
    TEST_ASSERT(!fs::exists(root / "zero-width-header.txt"));
    expect_patch_failure(
        root,
        "*** Begin Patch\n*** Environment ID:" + whitespace
            + "\n*** Add File: " + fs::name_string("empty-unicode-id.txt") + "\n+x\n*** End Patch\n"
    );
    TEST_ASSERT(!fs::exists(root / "empty-unicode-id.txt"));

    try {
        apply_patch(
            root.string(),
            "*** Begin Patch\n*** Add File: " + fs::name_string("whitespace-after-stars.txt")
                + "\n+x\n*** " + whitespace + "\n*** End Patch\n"
        );
        TEST_FAIL_MESSAGE("a whitespace-only suffix is not a structural patch line");
    } catch (const std::runtime_error& error) {
        TEST_ASSERT_EQ((std::string(error.what())), ("add file lines must start with +"));
    }
    TEST_ASSERT(!fs::exists(root / "whitespace-after-stars.txt"));

    try {
        apply_patch(
            root.string(),
            "*** Begin Patch\n*** Update File: " + fs::name_string("bad-hunk.txt")
                + "\n@@bad\n*** End Patch\n"
        );
        TEST_FAIL_MESSAGE("invalid hunk header should retain its action path");
    } catch (const PatchDiagnostic& error) {
        TEST_ASSERT_EQ(
            (error.reason),
            (remote_exec::contract::PatchFailureReason::InvalidHunkHeader)
        );
        TEST_ASSERT_EQ((error.path), (fs::name_string("bad-hunk.txt")));
    }

    // Complete syntax still precedes execution, including after large content.
    expect_patch_failure(
        root,
        "*** Begin Patch\n*** Add File: " + fs::name_string("malformed-long-footer.txt") + "\n+"
            + long_line + "\n*** End Patch\nunexpected trailer\n"
    );
    TEST_ASSERT(!fs::exists(root / "malformed-long-footer.txt"));
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
static void assert_patch_update_preserves_existing_mode(const fs::path& root) {
    const fs::path script = root / "script.sh";
    write_text(script, "#!/bin/sh\nexit 0\n");
    TEST_ASSERT_EQ((chmod(script.string().c_str(), 0755)), (0));
    const fs::path alias = root / "script-hardlink.sh";
    TEST_ASSERT_EQ((link(script.string().c_str(), alias.string().c_str())), (0));

    const std::string patch = "*** Begin Patch\n"
                              "*** Update File: "
                              + fs::name_string("script.sh")
                              + "\n"
                                "@@\n"
                                "-exit 0\n"
                                "+exit 1\n"
                                "*** End Patch\n";

    PatchApplyResult result = apply_patch(root.string(), patch);
    TEST_ASSERT_NE((result.output.find("M " + fs::name_string("script.sh"))), (std::string::npos));

    struct stat st;
    TEST_ASSERT_EQ((stat(script.string().c_str(), &st)), (0));
    TEST_ASSERT_EQ(((st.st_mode & 0777)), (0755));
    TEST_ASSERT_EQ((read_text(alias)), ("#!/bin/sh\nexit 1\n"));
}

static void assert_patch_writes_follow_symlinks(const fs::path& root) {
    const fs::path target = root / "symlink-target.txt";
    const fs::path link = root / "symlink.txt";
    write_text(target, "old\n");
    fs::create_symlink(fs::path("symlink-target.txt"), link);

    const std::string add_patch = "*** Begin Patch\n"
                                  "*** Add File: "
                                  + fs::name_string("symlink.txt")
                                  + "\n"
                                    "+new\n"
                                    "*** End Patch\n";
    PatchApplyResult add_result = apply_patch(root.string(), add_patch);
    TEST_ASSERT_EQ((add_result.updated_paths.size()), (1));
    TEST_ASSERT_EQ((add_result.updated_paths[0]), ("A symlink.txt"));
    TEST_ASSERT_EQ((read_text(target)), ("new\n"));
    TEST_ASSERT_EQ((fs::read_symlink(link)), (fs::path("symlink-target.txt")));

    write_text(target, "before\n");
    const std::string update_patch = "*** Begin Patch\n"
                                     "*** Update File: "
                                     + fs::name_string("symlink.txt")
                                     + "\n"
                                       "@@\n"
                                       "-before\n"
                                       "+after\n"
                                       "*** End Patch\n";
    PatchApplyResult update_result = apply_patch(root.string(), update_patch);
    TEST_ASSERT_EQ((update_result.updated_paths.size()), (1));
    TEST_ASSERT_EQ((update_result.updated_paths[0]), ("M symlink.txt"));
    TEST_ASSERT_EQ((read_text(target)), ("after\n"));
    TEST_ASSERT_EQ((fs::read_symlink(link)), (fs::path("symlink-target.txt")));
}
#endif

static fs::path make_test_root() {
    const fs::path root = fs::unique_test_root("remote-exec-xp-patch-test");
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
}

#ifdef REMOTE_EXEC_CPP_HAS_TEXT_ENCODING
static void assert_multibyte_utf8_detection() {
    std::string sample;
    for (unsigned int index = 0; index < 32U; ++index) {
        sample += "\xC2\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80\n";
    }
    // Two-, three-, and four-byte characters traverse unnamed detector states.
    TEST_ASSERT_EQ((detect_encoding_label(sample)), ("UTF-8"));
}
#endif

static void assert_patch_size_limits(const fs::path& root) {
    {
        const std::string prefix =
            "*** Begin Patch\n*** Add File: " + fs::name_string("exact-input.txt") + "\n+";
        const std::string suffix = "\n*** End Patch\n";
        std::string exact_input;
        exact_input.reserve(PATCH_MAX_INPUT_BYTES + 1U);
        exact_input += prefix;
        exact_input.append(PATCH_MAX_INPUT_BYTES - prefix.size() - suffix.size(), 'a');
        exact_input += suffix;
        TEST_ASSERT_EQ((exact_input.size()), (PATCH_MAX_INPUT_BYTES));
        TEST_ASSERT_EQ((apply_patch(root.string(), exact_input).updated_paths.size()), (1U));

        bool limited = false;
        try {
            exact_input.push_back('\n');
            apply_patch(root.string(), exact_input);
        } catch (const PatchLimitError&) {
            limited = true;
        }
        TEST_ASSERT(limited);
    }

    const auto boundary = root / "file-at-limit.txt";
    const auto fill_bytes = PATCH_MAX_FILE_BYTES - 5U;
    write_repeated_text(boundary, "old\n", 'x', fill_bytes, "\n");
    const auto exact_update = apply_patch(
        root.string(),
        "*** Begin Patch\n*** Update File: " + fs::name_string("file-at-limit.txt")
            + "\n@@\n-old\n+new\n*** End Patch\n"
    );
    TEST_ASSERT_EQ((exact_update.updated_paths.size()), (1U));
    assert_repeated_text(boundary, "new\n", 'x', fill_bytes, "\n");
    // The original file fits, but the result does not. It must be rejected
    // before opening/truncating that file, including a move's destination.
    bool limited = false;
    try {
        apply_patch(
            root.string(),
            "*** Begin Patch\n*** Update File: " + fs::name_string("file-at-limit.txt")
                + "\n@@\n-new\n+new\n+extra\n*** End "
                  "Patch\n"
        );
    } catch (const PatchLimitError&) {
        limited = true;
    }
    TEST_ASSERT(limited);
    assert_repeated_text(boundary, "new\n", 'x', fill_bytes, "\n");
    const auto destination = root / "move-limit-destination.txt";
    write_text(destination, "keep destination\n");
    limited = false;
    try {
        apply_patch(
            root.string(),
            "*** Begin Patch\n*** Update File: " + fs::name_string("file-at-limit.txt")
                + "\n"
                  "*** Move to: "
                + fs::name_string("move-limit-destination.txt")
                + "\n@@\n-new\n+new\n+extra\n*** End Patch\n"
        );
    } catch (const PatchLimitError&) {
        limited = true;
    }
    TEST_ASSERT(limited);
    assert_repeated_text(boundary, "new\n", 'x', fill_bytes, "\n");
    TEST_ASSERT_EQ((read_text(destination)), ("keep destination\n"));

    const auto oversized = root / "file-over-limit.txt";
    write_repeated_text(oversized, "new\n", 'x', fill_bytes, "\n!");
    limited = false;
    try {
        apply_patch(
            root.string(),
            "*** Begin Patch\n*** Add File: " + fs::name_string("before-limit.txt")
                + "\n+kept\n"
                  "*** Update File: "
                + fs::name_string("file-over-limit.txt") + "\n@@\n-new\n+changed\n*** End Patch\n"
        );
    } catch (const PatchApplyPartialError& error) {
        limited = error.limit_exceeded();
        TEST_ASSERT_EQ(
            (error.updated_paths()),
            (std::vector<std::string>({"A " + fs::name_string("before-limit.txt")}))
        );
    }
    TEST_ASSERT(limited);
    TEST_ASSERT_EQ((read_text(root / "before-limit.txt")), ("kept\n"));
    assert_repeated_text(oversized, "new\n", 'x', fill_bytes, "\n!");
    TEST_ASSERT_EQ(
        (apply_patch(
             root.string(),
             "*** Begin Patch\n*** Delete File: " + fs::name_string("file-over-limit.txt")
                 + "\n*** End Patch\n"
        )
             .updated_paths.size()),
        (1U)
    );
    TEST_ASSERT(!fs::exists(oversized));
}

static std::string patch_lines(const std::vector<std::string>& lines, char prefix = 0) {
    std::string text;
    for (const auto& line : lines) {
        if (prefix)
            text.push_back(prefix);
        text += line;
        text.push_back('\n');
    }
    return text;
}

static void assert_patch_matcher_differential(const fs::path& root) {
    // A small independent vector oracle keeps matching priority and the exact
    // C++ EOF semantics visible while exercising both direct and rolling scans.
    std::uint32_t random = 0x4237U;
    const auto next = [&]() {
        random = random * 1664525U + 1013904223U;
        return random;
    };
    const auto path = root / "matcher-oracle.txt";
    const auto name = fs::name_string("matcher-oracle.txt");
    for (unsigned trial = 0U; trial < 200U; ++trial) {
        std::vector<std::string> source;
        const auto rows = 12U + next() % 40U;
        for (unsigned i = 0U; i < rows; ++i)
            source.push_back(std::string(next() % 3U, static_cast<char>('a' + next() % 3U)));
        const auto begin = next() % rows;
        const auto count = 1U + next() % std::min<std::size_t>(16U, rows - begin);
        std::vector<std::string> old(source.begin() + begin, source.begin() + begin + count);
        if (trial % 3U == 0U)
            old.back() += "missing";
        const bool eof = trial % 4U == 0U;
        const std::vector<std::string> replacement = {"replacement", trial % 2U ? "tail" : ""};
        const auto original = patch_lines(source);
        write_text(path, original);
        std::size_t match = std::string::npos;
        for (std::size_t candidate = eof ? rows - count : 0U; candidate <= rows - count;
             ++candidate) {
            if (std::equal(old.begin(), old.end(), source.begin() + candidate)) {
                match = candidate;
                break;
            }
            if (eof)
                break;
        }
        const auto patch = "*** Begin Patch\n*** Update File: " + name + "\n@@\n"
                           + patch_lines(old, '-') + patch_lines(replacement, '+')
                           + (eof ? "*** End of File\n" : "") + "*** End Patch\n";
        patch_testing::reset_match_stats(trial % 2U == 0U);
        if (match == std::string::npos) {
            expect_patch_failure(root, patch);
            TEST_ASSERT_EQ((read_text(path)), (original));
        } else {
            source.erase(source.begin() + match, source.begin() + match + count);
            source.insert(source.begin() + match, replacement.begin(), replacement.end());
            apply_patch(root.string(), patch);
            TEST_ASSERT_EQ((read_text(path)), (patch_lines(source)));
        }
    }
    patch_testing::reset_match_stats();
}

static void assert_patch_matcher_scan_costs(const fs::path& root) {
    const auto path = root / "matcher-cost.txt";
    const auto name = fs::name_string("matcher-cost.txt");
    for (const std::size_t rows : {2048U, 4096U, 8192U}) {
        const auto pattern_rows = rows / 8U;
        std::string text, pattern;
        for (std::size_t i = 0U; i < rows; ++i)
            text += "a\n";
        for (std::size_t i = 1U; i < pattern_rows; ++i)
            pattern += " a\n";
        pattern += "-b\n+changed\n";
        write_text(path, text);
        patch_testing::reset_match_stats();
        expect_patch_failure(
            root,
            "*** Begin Patch\n*** Update File: " + name + "\n@@\n" + pattern + "*** End Patch\n"
        );
        const auto stats = patch_testing::get_match_stats();
        TEST_ASSERT(stats.rows < 8U * rows);
        TEST_ASSERT(stats.comparisons <= pattern_rows);
        TEST_ASSERT(stats.hashed_rows <= 3U * rows);
        TEST_ASSERT_EQ((read_text(path)), (text));
        if (std::getenv("REMOTE_EXEC_CPP_PATCH_BENCH"))
            std::fprintf(
                stderr,
                "patch repeated-prefix mismatch: rows=%llu pattern=%llu advances=%llu "
                "comparisons=%llu hashed_rows=%llu\n",
                static_cast<unsigned long long>(rows),
                static_cast<unsigned long long>(pattern_rows),
                static_cast<unsigned long long>(stats.rows),
                static_cast<unsigned long long>(stats.comparisons),
                static_cast<unsigned long long>(stats.hashed_rows)
            );
    }

    std::string source, patch = "*** Begin Patch\n*** Update File: " + name + "\n";
    std::string expected;
    const std::size_t rows = 8192U;
    for (std::size_t i = 0U; i < rows; ++i) {
        const auto line = "row-" + std::to_string(i);
        source += line + "\n";
        if (i % 8U == 0U) {
            patch += "@@\n-" + line + "\n+replaced\n";
            expected += "replaced\n";
        } else {
            expected += line + "\n";
        }
    }
    patch += "*** End Patch\n";
    write_text(path, source);
    patch_testing::reset_match_stats();
    apply_patch(root.string(), patch);
    const auto stats = patch_testing::get_match_stats();
    TEST_ASSERT(stats.rows < rows * 8U);
    TEST_ASSERT_EQ((read_text(path)), (expected));
    if (std::getenv("REMOTE_EXEC_CPP_PATCH_BENCH"))
        std::fprintf(
            stderr,
            "patch 1024 hunks: advances=%llu comparisons=%llu\n",
            static_cast<unsigned long long>(stats.rows),
            static_cast<unsigned long long>(stats.comparisons)
        );

    if (std::getenv("REMOTE_EXEC_CPP_PATCH_BENCH")) {
        const auto started = std::chrono::steady_clock::now();
        for (unsigned i = 0U; i < 20U; ++i) {
            write_text(path, source);
            apply_patch(root.string(), patch);
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - started
        )
                                 .count();
        std::fprintf(
            stderr,
            "patch benchmark: 20 x 1024 hunks / 8192 rows = %lld us\n",
            static_cast<long long>(elapsed)
        );
    }
    patch_testing::reset_match_stats();
}

static bool reduced_patch_test_profile_enabled() {
    const char* profile = std::getenv("REMOTE_EXEC_CPP_PATCH_TEST_PROFILE");
    return profile && std::strcmp(profile, "REDUCED") == 0;
}

int main() {
    TEST_SUITE("patch");
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    test_encoding_probe_preserves_native_read_failures();
#endif

    const bool reduced_profile = reduced_patch_test_profile_enabled();
    if (reduced_profile)
        std::fprintf(stderr, "test_patch: REDUCED profile enabled\n");

    const fs::path root = make_test_root();
    test_patch_codecs::run(root);
    assert_patch_matcher_differential(root);
    assert_patch_matcher_scan_costs(root);
    assert_streaming_encoding_detection(root);
    if (!reduced_profile) {
        assert_text_ownership_and_chunk_encoding();
        assert_lazy_patch_lines(root);
        assert_borrowed_patch_control_lines(root);
        assert_patch_size_limits(root);
    }

    write_text(root / "hello.txt", "hello\n");
    const std::string update_patch = "*** Begin Patch\n"
                                     "*** Update File: "
                                     + fs::name_string("hello.txt")
                                     + "\n"
                                       "@@\n"
                                       "-hello\n"
                                       "+hello xp\n"
                                       "*** End Patch\n";

    PatchApplyResult update_result = apply_patch(root.string(), update_patch);
    TEST_ASSERT_NE(
        (update_result.output.find("M " + fs::name_string("hello.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((update_result.updated_paths.size()), (1));
    TEST_ASSERT_EQ((update_result.updated_paths[0]), ("M hello.txt"));
    TEST_ASSERT_EQ((read_text(root / "hello.txt")), ("hello xp\n"));
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    assert_patch_update_preserves_existing_mode(root);
    assert_patch_writes_follow_symlinks(root);
#endif

    write_text(root / "crlf.txt", "hello\r\nworld\r\n");
    const std::string crlf_patch = "*** Begin Patch\n"
                                   "*** Update File: "
                                   + fs::name_string("crlf.txt")
                                   + "\n"
                                     "@@\n"
                                     "-hello\n"
                                     "+hello xp\n"
                                     "*** End Patch\n";

    PatchApplyResult crlf_result = apply_patch(root.string(), crlf_patch);
    TEST_ASSERT_NE(
        (crlf_result.output.find("M " + fs::name_string("crlf.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "crlf.txt")), ("hello xp\r\nworld\r\n"));

    const std::string empty_patch = "*** Begin Patch\n*** End Patch\n";
    PatchApplyResult empty_result = apply_patch(root.string(), empty_patch);
    TEST_ASSERT(empty_result.updated_paths.empty());
    TEST_ASSERT(empty_result.environment_id.empty());

    const std::string environment_id_patch = "*** Begin Patch\n"
                                             "*** Environment ID: another-environment\n"
                                             "*** Add File: "
                                             + fs::name_string("environment-id.txt")
                                             + "\n"
                                               "+created\n"
                                               "*** End Patch\n";
    PatchApplyResult environment_id_result = apply_patch(root.string(), environment_id_patch);
    TEST_ASSERT_EQ((environment_id_result.environment_id), ("another-environment"));
    TEST_ASSERT_EQ((read_text(root / "environment-id.txt")), ("created\n"));

    const std::string empty_environment_id_patch = "*** Begin Patch\n"
                                                   "*** Environment ID: \n"
                                                   "*** End Patch\n";
    expect_patch_failure(root, empty_environment_id_patch);

    write_text(root / "blank-context.txt", "before\n\nafter\n");
    const std::string blank_context_patch = "*** Begin Patch\n"
                                            "*** Update File: "
                                            + fs::name_string("blank-context.txt")
                                            + "\n"
                                              " before\n"
                                              "\n"
                                              "-after\n"
                                              "+changed\n"
                                              "*** End Patch\n";

    PatchApplyResult blank_context_result = apply_patch(root.string(), blank_context_patch);
    TEST_ASSERT_NE(
        (blank_context_result.output.find("M " + fs::name_string("blank-context.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "blank-context.txt")), ("before\n\nchanged\n"));

    write_text(root / "eof-separator.txt", "old\n");
    const std::string eof_separator_patch = "*** Begin Patch\n"
                                            "*** Update File: "
                                            + fs::name_string("eof-separator.txt")
                                            + "\n"
                                              "@@\n"
                                              " old\n"
                                              "+after\n"
                                              "*** End of File\n"
                                              "\n"
                                              "@@\n"
                                              "+final\n"
                                              "*** End Patch\n";

    PatchApplyResult eof_separator_result = apply_patch(root.string(), eof_separator_patch);
    TEST_ASSERT_NE(
        (eof_separator_result.output.find("M " + fs::name_string("eof-separator.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "eof-separator.txt")), ("old\nafter\nfinal\n"));

    const std::string unicode_whitespace_patch = "\xC2\xA0*** Begin Patch\xE3\x80\x80\n"
                                                 "\xE2\x80\x83*** Add File: "
                                                 + fs::name_string("unicode-whitespace.txt")
                                                 + "\xE2\x80\x82\n"
                                                   "+created\n"
                                                   "\xE2\x80\xAF*** End Patch\xE1\x9A\x80\n";
    PatchApplyResult unicode_whitespace_result =
        apply_patch(root.string(), unicode_whitespace_patch);
    TEST_ASSERT_NE(
        (unicode_whitespace_result.output.find("A " + fs::name_string("unicode-whitespace.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "unicode-whitespace.txt")), ("created\n"));

    const std::string add_patch = "*** Begin Patch\n"
                                  "*** Add File: "
                                  + fs::name_string("new.txt")
                                  + "\n"
                                    "+new file\n"
                                    "*** End Patch\n";

    PatchApplyResult add_result = apply_patch(root.string(), add_patch);
    TEST_ASSERT_NE(
        (add_result.output.find("A " + fs::name_string("new.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "new.txt")), ("new file\n"));

    const fs::path absolute_path = root / "absolute.txt";
    const std::string absolute_add_patch = "*** Begin Patch\n"
                                           "*** Add File: "
                                           + absolute_path.string()
                                           + "\n"
                                             "+absolute file\n"
                                             "*** End Patch\n";

    PatchApplyResult absolute_add_result = apply_patch(root.string(), absolute_add_patch);
    TEST_ASSERT_NE((absolute_add_result.output.find("A ")), (std::string::npos));
    TEST_ASSERT_EQ((read_text(absolute_path)), ("absolute file\n"));

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    const fs::path windows_posix_root = root / "windows-posix-root";
    const fs::path windows_posix_workdir = windows_posix_root / "work";
    fs::create_directories(windows_posix_workdir);
    const std::string windows_posix_patch = "*** Begin Patch\n"
                                            "*** Add File: /work/"
                                            + fs::name_string("rooted.txt")
                                            + "\n"
                                              "+rooted file\n"
                                              "*** End Patch\n";
    PatchApplyResult windows_posix_result = apply_patch(
        windows_posix_workdir.string(),
        windows_posix_patch,
        nullptr,
        windows_posix_root.string()
    );
    TEST_ASSERT_NE((windows_posix_result.output.find("A ")), (std::string::npos));
    TEST_ASSERT_EQ((read_text(windows_posix_workdir / "rooted.txt")), ("rooted file\n"));
#endif

    const std::string absolute_update_patch = "*** Begin Patch\n"
                                              "*** Update File: "
                                              + absolute_path.string()
                                              + "\n"
                                                "@@\n"
                                                "-absolute file\n"
                                                "+absolute update\n"
                                                "*** End Patch\n";

    PatchApplyResult absolute_update_result = apply_patch(root.string(), absolute_update_patch);
    TEST_ASSERT_NE((absolute_update_result.output.find("M ")), (std::string::npos));
    TEST_ASSERT_EQ((read_text(absolute_path)), ("absolute update\n"));

    const std::string move_patch = "*** Begin Patch\n"
                                   "*** Update File: "
                                   + fs::name_string("new.txt")
                                   + "\n"
                                     "*** Move to: "
                                   + fs::name_string("moved.txt")
                                   + "\n"
                                     "@@\n"
                                     "-new file\n"
                                     "+moved file\n"
                                     "*** End Patch\n";

    PatchApplyResult move_result = apply_patch(root.string(), move_patch);
    TEST_ASSERT_NE(
        (move_result.output.find("M " + fs::name_string("moved.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT(!fs::exists(root / "new.txt"));
    TEST_ASSERT_EQ((read_text(root / "moved.txt")), ("moved file\n"));

    const std::string delete_patch = "*** Begin Patch\n"
                                     "*** Delete File: "
                                     + fs::name_string("moved.txt")
                                     + "\n"
                                       "*** End Patch\n";

    PatchApplyResult delete_result = apply_patch(root.string(), delete_patch);
    TEST_ASSERT_NE(
        (delete_result.output.find("D " + fs::name_string("moved.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT(!fs::exists(root / "moved.txt"));

    write_text(root / "missing-header.txt", "before\nmiddle\n");
    const std::string missing_header_patch = "*** Begin Patch\n"
                                             "*** Update File: "
                                             + fs::name_string("missing-header.txt")
                                             + "\n"
                                               "-before\n"
                                               "+after\n"
                                               "*** End Patch\n";

    PatchApplyResult missing_header_result = apply_patch(root.string(), missing_header_patch);
    TEST_ASSERT_NE(
        (missing_header_result.output.find("M " + fs::name_string("missing-header.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "missing-header.txt")), ("after\nmiddle\n"));

    write_text(root / "plain-add.txt", "alpha\nbeta\n");
    const std::string plain_add_patch = "*** Begin Patch\n"
                                        "*** Update File: "
                                        + fs::name_string("plain-add.txt")
                                        + "\n"
                                          "+gamma\n"
                                          "*** End Patch\n";

    PatchApplyResult plain_add_result = apply_patch(root.string(), plain_add_patch);
    TEST_ASSERT_NE(
        (plain_add_result.output.find("M " + fs::name_string("plain-add.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "plain-add.txt")), ("alpha\nbeta\ngamma\n"));

    write_text(root / "eof.txt", "before\nmiddle\nbefore\n");
    const std::string eof_patch = "*** Begin Patch\n"
                                  "*** Update File: "
                                  + fs::name_string("eof.txt")
                                  + "\n"
                                    "@@\n"
                                    "-before\n"
                                    "+after\n"
                                    "*** End of File\n"
                                    "*** End Patch\n";

    PatchApplyResult eof_result = apply_patch(root.string(), eof_patch);
    TEST_ASSERT_NE(
        (eof_result.output.find("M " + fs::name_string("eof.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "eof.txt")), ("before\nmiddle\nafter\n"));

    write_text(root / "eof-fail.txt", "before\nmiddle\ntail\n");
    const std::string eof_fail_patch = "*** Begin Patch\n"
                                       "*** Update File: "
                                       + fs::name_string("eof-fail.txt")
                                       + "\n"
                                         "@@\n"
                                         "-before\n"
                                         "+after\n"
                                         "*** End of File\n"
                                         "*** End Patch\n";

    expect_patch_failure(root, eof_fail_patch);
    TEST_ASSERT_EQ((read_text(root / "eof-fail.txt")), ("before\nmiddle\ntail\n"));

    write_text(root / "append.txt", "before\ntail\n");
    const std::string append_patch = "*** Begin Patch\n"
                                     "*** Update File: "
                                     + fs::name_string("append.txt")
                                     + "\n"
                                       "@@ tail\n"
                                       "+after\n"
                                       "*** End of File\n"
                                       "*** End Patch\n";

    PatchApplyResult append_result = apply_patch(root.string(), append_patch);
    TEST_ASSERT_NE(
        (append_result.output.find("M " + fs::name_string("append.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "append.txt")), ("before\ntail\nafter\n"));

    write_text(root / "append-repeat.txt", "before\ntail\nmiddle\ntail\n");
    const std::string append_repeat_patch = "*** Begin Patch\n"
                                            "*** Update File: "
                                            + fs::name_string("append-repeat.txt")
                                            + "\n"
                                              "@@ tail\n"
                                              "+after\n"
                                              "*** End of File\n"
                                              "*** End Patch\n";

    PatchApplyResult append_repeat_result = apply_patch(root.string(), append_repeat_patch);
    TEST_ASSERT_NE(
        (append_repeat_result.output.find("M " + fs::name_string("append-repeat.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ(
        (read_text(root / "append-repeat.txt")),
        ("before\ntail\nmiddle\ntail\nafter\n")
    );

    write_text(root / "repeat.txt", "a\nmarker\nb\nmarker\nc\n");
    const std::string repeat_patch = "*** Begin Patch\n"
                                     "*** Update File: "
                                     + fs::name_string("repeat.txt")
                                     + "\n"
                                       "@@ marker\n"
                                       "+first\n"
                                       "@@ marker\n"
                                       "+second\n"
                                       "*** End Patch\n";

    PatchApplyResult repeat_result = apply_patch(root.string(), repeat_patch);
    TEST_ASSERT_NE(
        (repeat_result.output.find("M " + fs::name_string("repeat.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "repeat.txt")), ("a\nfirst\nmarker\nb\nsecond\nmarker\nc\n"));

    write_text(root / "repeat-replace.txt", "old\nmarker\nold\nmarker\nold\n");
    const std::string repeat_replace_patch = "*** Begin Patch\n"
                                             "*** Update File: "
                                             + fs::name_string("repeat-replace.txt")
                                             + "\n"
                                               "@@ marker\n"
                                               "-old\n"
                                               "+first\n"
                                               "@@ marker\n"
                                               "-old\n"
                                               "+second\n"
                                               "*** End Patch\n";

    PatchApplyResult repeat_replace_result = apply_patch(root.string(), repeat_replace_patch);
    TEST_ASSERT_NE(
        (repeat_replace_result.output.find("M " + fs::name_string("repeat-replace.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ(
        (read_text(root / "repeat-replace.txt")),
        ("old\nmarker\nfirst\nmarker\nsecond\n")
    );

    write_text(root / "partial-first.txt", "before\n");
    const std::string partial_patch = "*** Begin Patch\n"
                                      "*** Update File: "
                                      + fs::name_string("partial-first.txt")
                                      + "\n"
                                        "@@\n"
                                        "-before\n"
                                        "+after\n"
                                        "*** Delete File: "
                                      + fs::name_string("missing.txt")
                                      + "\n"
                                        "*** End Patch\n";

    expect_patch_failure(root, partial_patch);
    TEST_ASSERT_EQ((read_text(root / "partial-first.txt")), ("after\n"));

    write_text(root / "partial-dir-first.txt", "before\n");
    fs::create_directories(root / "partial-dir");
    const std::string partial_dir_patch = "*** Begin Patch\n"
                                          "*** Update File: "
                                          + fs::name_string("partial-dir-first.txt")
                                          + "\n"
                                            "@@\n"
                                            "-before\n"
                                            "+after\n"
                                            "*** Delete File: "
                                          + fs::name_string("partial-dir")
                                          + "\n"
                                            "*** End Patch\n";

    expect_patch_failure(root, partial_dir_patch);
    TEST_ASSERT_EQ((read_text(root / "partial-dir-first.txt")), ("after\n"));

    write_text(root / "partial-hunk-first.txt", "before\n");
    write_text(root / "partial-hunk-second.txt", "unchanged\n");
    const std::string partial_hunk_patch = "*** Begin Patch\n"
                                           "*** Update File: "
                                           + fs::name_string("partial-hunk-first.txt")
                                           + "\n"
                                             "@@\n"
                                             "-before\n"
                                             "+after\n"
                                             "*** Update File: "
                                           + fs::name_string("partial-hunk-second.txt")
                                           + "\n"
                                             "@@\n"
                                             "-missing\n"
                                             "+changed\n"
                                             "*** End Patch\n";

    expect_patch_failure(root, partial_hunk_patch);
    TEST_ASSERT_EQ((read_text(root / "partial-hunk-first.txt")), ("after\n"));
    TEST_ASSERT_EQ((read_text(root / "partial-hunk-second.txt")), ("unchanged\n"));

    write_text(root / "partial-parent-first.txt", "before\n");
    write_text(root / "partial-blocked", "not a directory\n");
    const std::string partial_parent_patch = "*** Begin Patch\n"
                                             "*** Update File: "
                                             + fs::name_string("partial-parent-first.txt")
                                             + "\n"
                                               "@@\n"
                                               "-before\n"
                                               "+after\n"
                                               "*** Add File: "
                                             + fs::name_string("partial-blocked/child.txt")
                                             + "\n"
                                               "+child\n"
                                               "*** End Patch\n";

    expect_patch_failure(root, partial_parent_patch);
    TEST_ASSERT_EQ((read_text(root / "partial-parent-first.txt")), ("after\n"));
    TEST_ASSERT(!fs::exists(root / "partial-blocked" / "child.txt"));

    const std::string add_then_update_patch = "*** Begin Patch\n"
                                              "*** Add File: "
                                              + fs::name_string("planned.txt")
                                              + "\n"
                                                "+before\n"
                                                "*** Update File: "
                                              + fs::name_string("planned.txt")
                                              + "\n"
                                                "@@\n"
                                                "-before\n"
                                                "+after\n"
                                                "*** End Patch\n";

    PatchApplyResult add_then_update_result = apply_patch(root.string(), add_then_update_patch);
    TEST_ASSERT_NE(
        (add_then_update_result.output.find("A " + fs::name_string("planned.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_NE(
        (add_then_update_result.output.find("M " + fs::name_string("planned.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_EQ((read_text(root / "planned.txt")), ("after\n"));

    write_text(root / "planned-delete.txt", "before\n");
    const std::string update_then_delete_patch = "*** Begin Patch\n"
                                                 "*** Update File: "
                                                 + fs::name_string("planned-delete.txt")
                                                 + "\n"
                                                   "@@\n"
                                                   "-before\n"
                                                   "+after\n"
                                                   "*** Delete File: "
                                                 + fs::name_string("planned-delete.txt")
                                                 + "\n"
                                                   "*** End Patch\n";

    PatchApplyResult update_then_delete_result =
        apply_patch(root.string(), update_then_delete_patch);
    TEST_ASSERT_NE(
        (update_then_delete_result.output.find("M " + fs::name_string("planned-delete.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_NE(
        (update_then_delete_result.output.find("D " + fs::name_string("planned-delete.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT(!fs::exists(root / "planned-delete.txt"));

    write_text(root / "planned-move-old.txt", "before\n");
    const std::string move_then_update_patch = "*** Begin Patch\n"
                                               "*** Update File: "
                                               + fs::name_string("planned-move-old.txt")
                                               + "\n"
                                                 "*** Move to: "
                                               + fs::name_string("planned-move-new.txt")
                                               + "\n"
                                                 "@@\n"
                                                 "-before\n"
                                                 "+middle\n"
                                                 "*** Update File: "
                                               + fs::name_string("planned-move-new.txt")
                                               + "\n"
                                                 "@@\n"
                                                 "-middle\n"
                                                 "+after\n"
                                                 "*** End Patch\n";

    PatchApplyResult move_then_update_result = apply_patch(root.string(), move_then_update_patch);
    TEST_ASSERT_NE(
        (move_then_update_result.output.find("M " + fs::name_string("planned-move-new.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT(!fs::exists(root / "planned-move-old.txt"));
    TEST_ASSERT_EQ((read_text(root / "planned-move-new.txt")), ("after\n"));

    const std::string add_then_delete_patch = "*** Begin Patch\n"
                                              "*** Add File: "
                                              + fs::name_string("planned-transient.txt")
                                              + "\n"
                                                "+hello\n"
                                                "*** Delete File: "
                                              + fs::name_string("planned-transient.txt")
                                              + "\n"
                                                "*** End Patch\n";

    PatchApplyResult add_then_delete_result = apply_patch(root.string(), add_then_delete_patch);
    TEST_ASSERT_NE(
        (add_then_delete_result.output.find("A " + fs::name_string("planned-transient.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT_NE(
        (add_then_delete_result.output.find("D " + fs::name_string("planned-transient.txt"))),
        (std::string::npos)
    );
    TEST_ASSERT(!fs::exists(root / "planned-transient.txt"));

    const fs::path blocked_path = root / "blocked.txt";
    fs::create_directories(blocked_path);
    write_text(blocked_path / "child.txt", "child\n");
    const std::string blocked_add_patch = "*** Begin Patch\n"
                                          "*** Add File: "
                                          + fs::name_string("blocked.txt")
                                          + "\n"
                                            "+blocked\n"
                                            "*** End Patch\n";

    expect_patch_failure(root, blocked_add_patch);
    TEST_ASSERT(!fs::exists(root / "blocked.txt.tmp"));

#ifdef REMOTE_EXEC_CPP_HAS_TEXT_ENCODING
    assert_multibyte_utf8_detection();

    // Encoding autodetection: a patch target in a legacy encoding is decoded,
    // the hunks are applied to the decoded text, and the result is written back
    // in the same encoding. Without the option the same patch must fail rather
    // than corrupt the file.
    const fs::path sjis_path = root / "legacy-sjis.txt";
    // Shift_JIS bytes for the two-line text below.
    fs::write_file_bytes(
        sjis_path,
        "\x89\xbf\x8a\x69\x82\xf0\x94\xbd\x89\x66\x82\xb5\x82\xdc\x82\xb7\x81\x42\x0a"
        "\x8e\x9f\x82\xcc\x8d\x73\x82\xc5\x82\xb7\x81\x42\x0a"
    );
    const std::string legacy_patch = "*** Begin Patch\n"
                                     "*** Update File: "
                                     + fs::name_string("legacy-sjis.txt")
                                     + "\n"
                                       "@@\n"
                                       "-価格を反映します。\n"
                                       "+価格を更新します。\n"
                                       "*** End Patch\n";

    PatchApplyOptions autodetect_options;
    autodetect_options.allow_encoding_autodetect = true;
    const auto before_unrepresentable = fs::read_file_bytes(sjis_path);
    bool new_text_rejected = false;
    try {
        apply_patch_with_options(
            root.string(),
            "*** Begin Patch\n*** Update File: " + fs::name_string("legacy-sjis.txt")
                + "\n@@\n"
                  "-価格を反映します。\n+価格\xf0\x9f\x99\x82\n*** End Patch\n",
            nullptr,
            std::string(),
            autodetect_options
        );
    } catch (const std::exception&) {
        new_text_rejected = true;
    }
    TEST_ASSERT(new_text_rejected);
    TEST_ASSERT_EQ((fs::read_file_bytes(sjis_path)), (before_unrepresentable));
    PatchApplyResult legacy_result = apply_patch_with_options(
        root.string(),
        legacy_patch,
        nullptr,
        std::string(),
        autodetect_options
    );
    TEST_ASSERT_NE(
        (legacy_result.output.find("M " + fs::name_string("legacy-sjis.txt"))),
        (std::string::npos)
    );
    // The rewritten file keeps the Shift_JIS bytes for the new first line and
    // the untouched second line, so it is still not valid UTF-8.
    TEST_ASSERT_EQ(
        (fs::read_file_bytes(sjis_path)),
        (std::string(
            "\x89\xbf\x8a\x69\x82\xf0\x8d\x58\x90\x56\x82\xb5\x82\xdc\x82\xb7"
            "\x81\x42\x0a"
            "\x8e\x9f\x82\xcc\x8d\x73\x82\xc5\x82\xb7\x81\x42\x0a"
        ))
    );

    const fs::path explicit_sjis_path = root / "explicit-sjis.txt";
    const std::string explicit_original = "日本語です。\n";
    std::string explicit_original_bytes;
    LegacyEncoding explicit_sjis;
    TEST_ASSERT(legacy_encoding_from_label("SHIFT_JIS", &explicit_sjis));
    TEST_ASSERT(legacy_encoding_encode(explicit_sjis, explicit_original, &explicit_original_bytes));
    fs::write_file_bytes(explicit_sjis_path, explicit_original_bytes);
    PatchApplyOptions explicit_options;
    explicit_options.allow_encoding_autodetect = true;
    explicit_options.encoding = "Shift_JIS";
    const auto explicit_result = apply_patch_with_options(
        root.string(),
        "*** Begin Patch\n*** Update File: " + fs::name_string("explicit-sjis.txt")
            + "\n@@\n-日本語です。\n+漢字です。\n*** End Patch\n",
        nullptr,
        std::string(),
        explicit_options
    );
    TEST_ASSERT_NE(
        (explicit_result.output.find("M " + fs::name_string("explicit-sjis.txt"))),
        (std::string::npos)
    );
    DetectedTextEncoding expected_sjis;
    TEST_ASSERT(text_encoding_from_label("Shift_JIS", &expected_sjis));
    TEST_ASSERT_EQ(
        (fs::read_file_bytes(explicit_sjis_path)),
        (encode_text(expected_sjis, "漢字です。\n"))
    );

    const fs::path iso2022_path = root / "legacy-iso2022-jp.txt";
    LegacyEncoding iso2022_jp_encoding;
    TEST_ASSERT(legacy_encoding_from_label("ISO-2022-JP", &iso2022_jp_encoding));
    const std::string iso2022_original = "日本語です。\n";
    std::string iso2022_original_bytes;
    TEST_ASSERT(
        legacy_encoding_encode(iso2022_jp_encoding, iso2022_original, &iso2022_original_bytes)
    );
    fs::write_file_bytes(iso2022_path, iso2022_original_bytes);
    const std::string iso2022_patch = "*** Begin Patch\n"
                                      "*** Update File: "
                                      + fs::name_string("legacy-iso2022-jp.txt")
                                      + "\n"
                                        "@@\n"
                                        "-日本語です。\n"
                                        "+日本語を更新します。\n"
                                        "*** End Patch\n";
    const auto iso2022_result = apply_patch_with_options(
        root.string(),
        iso2022_patch,
        nullptr,
        std::string(),
        autodetect_options
    );
    TEST_ASSERT_NE(
        (iso2022_result.output.find("M " + fs::name_string("legacy-iso2022-jp.txt"))),
        (std::string::npos)
    );
    std::string iso2022_expected_bytes;
    TEST_ASSERT(legacy_encoding_encode(
        iso2022_jp_encoding,
        "日本語を更新します。\n",
        &iso2022_expected_bytes
    ));
    TEST_ASSERT_EQ((fs::read_file_bytes(iso2022_path)), (iso2022_expected_bytes));

    // Without the option the same legacy target cannot be decoded.
    const fs::path legacy_plain_path = root / "legacy-plain.txt";
    fs::write_file_bytes(
        legacy_plain_path,
        "\x89\xbf\x8a\x69\x82\xf0\x94\xbd\x89\x66\x82\xb5\x82\xdc\x82\xb7\x81\x42\x0a"
        "\x8e\x9f\x82\xcc\x8d\x73\x82\xc5\x82\xb7\x81\x42\x0a"
    );
    const std::string legacy_plain_patch = "*** Begin Patch\n"
                                           "*** Update File: "
                                           + fs::name_string("legacy-plain.txt")
                                           + "\n"
                                             "@@\n"
                                             "-価格を反映します。\n"
                                             "+価格を更新します。\n"
                                             "*** End Patch\n";
    expect_patch_failure(root, legacy_plain_patch);
    TEST_ASSERT_EQ(
        (fs::read_file_bytes(legacy_plain_path)),
        (std::string(
            "\x89\xbf\x8a\x69\x82\xf0\x94\xbd\x89\x66\x82\xb5\x82\xdc\x82\xb7"
            "\x81\x42\x0a"
            "\x8e\x9f\x82\xcc\x8d\x73\x82\xc5\x82\xb7\x81\x42\x0a"
        ))
    );
#endif

    fs::remove_all(root);
    return 0;
}
