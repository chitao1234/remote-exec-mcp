#pragma once

#include <cstring>

#include "core/text_file.h"
#include "platform/scoped_file.h"
#include "test_allocation.h"
#include "test_filesystem.h"

namespace test_patch_codecs {

inline void check_load(
    const test_fs::path& path,
    const std::string& raw,
    const std::string& expected,
    std::uint32_t kind,
    bool autodetect = true
) {
    test_fs::write_file_bytes(path, raw);
    ScopedFile input(test_fs::open_file(path, "rb"));
    TEST_ASSERT(input.valid());
    const auto result = TextFile::load(input.get(), autodetect, raw.size(), raw.size());
    TEST_ASSERT_EQ((result.text()), (expected));
    TEST_ASSERT_EQ((result.encoding().kind_id), (kind));
    TEST_ASSERT_EQ((encode_text(result.encoding(), result.text())), (raw));
}

inline void run(const test_fs::path& root) {
    const auto path = root / "codec-source.txt";
    const auto utf8 = std::string(32U * 1024U - 1U, 'x') + "🙂\n";
    check_load(path, utf8, utf8, 0U, false);
    check_load(path, "\xef\xbb\xbf" + utf8, "\xef\xbb\xbf" + utf8, 0U);
    // An ESC without a JIS designation keeps the established UTF-8 priority.
    check_load(path, "ascii\x1b(B marker\n", "ascii\x1b(B marker\n", 0U);

    test_fs::write_file_bytes(path, "abcd");
    {
        ScopedFile input(test_fs::open_file(path, "rb"));
        bool limited = false;
        try {
            (void)TextFile::load(input.get(), false, 3U, 4U);
        } catch (const TextFileError& error) {
            limited = error.kind() == TextFileError::TOO_LARGE;
        }
        TEST_ASSERT(limited);
    }
    test_fs::write_file_bytes(path, std::string("\xff", 1U));
    {
        ScopedFile input(test_fs::open_file(path, "rb"));
        bool rejected = false;
        try {
            (void)TextFile::load(input.get(), false, 10U);
        } catch (const TextFileError& error) {
            rejected = error.kind() == TextFileError::DECODE_FAILED;
        }
        TEST_ASSERT(rejected);
    }

    const auto text = std::string(32U * 1024U - 2U, 'a') + "日本語🙂\n";
    for (const bool little : {false, true}) {
        DetectedTextEncoding encoding;
        encoding.kind_id = little ? 1U : 2U;
        encoding.bom = little ? "\xff\xfe" : "\xfe\xff";
        encoding.bom_length = 2U;
        check_load(path, encode_text(encoding, text), text, encoding.kind_id);
    }

#ifdef REMOTE_EXEC_CPP_HAS_TEXT_ENCODING
    DetectedTextEncoding iso;
    iso.kind_id = 3U;
    TEST_ASSERT(legacy_encoding_from_label("ISO-2022-JP", &iso.legacy));
    const auto iso_text = std::string(32U * 1024U - 1U, 'x') + "日本語\n";
    check_load(path, encode_text(iso, iso_text), iso_text, 3U);
    // Stateful encoding spans and the byte view API must agree with encoding
    // the complete input, including the final shift back to ASCII.
    TextEncoder encoder(iso);
    std::string encoded;
    const auto collect = [&](const char* bytes, std::size_t size) { encoded.append(bytes, size); };
    encoder.feed("日", std::strlen("日"), collect);
    encoder.feed("本語", std::strlen("本語"), collect);
    encoder.finish(collect);
    TEST_ASSERT_EQ((encoded), (encode_text(iso, "日本語")));
    {
        allocation_probe::Capture capture(1U);
        NewTextValidator validator(iso);
        for (std::size_t line = 0U; line < 20000U; ++line)
            validator.feed("日本語", std::strlen("日本語"));
        validator.finish();
        TEST_ASSERT(allocation_probe::matching < 32U);
        TEST_ASSERT(allocation_probe::largest <= 64U * 1024U);
    }
    bool unrepresentable = false;
    try {
        NewTextValidator validator(iso);
        validator.feed("🙂", std::strlen("🙂"));
        validator.finish();
    } catch (const TextFileError& error) {
        unrepresentable = error.kind() == TextFileError::ENCODE_FAILED;
    }
    TEST_ASSERT(unrepresentable);

    for (const auto label : {"SHIFT_JIS", "EUC-JP", "BIG5", "EUC-KR", "WINDOWS-1252"}) {
        DetectedTextEncoding encoding;
        encoding.kind_id = 3U;
        TEST_ASSERT(legacy_encoding_from_label(label, &encoding.legacy));
        const auto sample = std::strcmp(label, "WINDOWS-1252") == 0 ? "café€\n" : "中文\n";
        const auto raw = encode_text(encoding, sample);
        // The detector's answer depends on input length/language. The direct
        // decoder comparison here tests only the new span conversion contract.
        std::string span_encoded;
        TEST_ASSERT(
            legacy_encoding_encode(encoding.legacy, sample, std::strlen(sample), &span_encoded)
        );
        TEST_ASSERT_EQ((span_encoded), (raw));
    }
#endif
    test_fs::remove_all(path);
}

} // namespace test_patch_codecs
