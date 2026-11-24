#include "test_assert.h"
#include "test_terminal_scanner.h"
#include "test_winpty_output_filter.h"

#include <stdexcept>
#include <string>
#include <vector>

#include <windows.h>

#include "exec/console_output.h"
#include "exec/winpty_output_filter.h"
#include "platform/win32_utf8.h"

namespace {

std::wstring wide_from_units(const unsigned int* units, std::size_t count) {
    std::wstring wide;
    for (std::size_t index = 0; index < count; ++index) {
        wide.push_back(static_cast<wchar_t>(units[index]));
    }
    return wide;
}

bool code_page_available(unsigned int code_page) {
    const std::string ascii = "x";
    try {
        return utf8_from_windows_code_page_for_test(code_page, ascii) == ascii;
    } catch (const std::exception&) {
        return false;
    }
}

// Carry tests need the OS to reject incomplete sequences. Some code pages
// (notably GB18030 on XP) report ERROR_INVALID_FLAGS; NT 3.1 reports
// ERROR_INVALID_PARAMETER for that strict flag. Both need lenient conversion,
// so strict incomplete-byte rejection is not applicable there.
bool code_page_detects_incomplete_sequences(unsigned int code_page, const std::string& partial) {
    if (!code_page_available(code_page)) {
        return false;
    }
    SetLastError(0);
    const int result = MultiByteToWideChar(
        static_cast<UINT>(code_page),
        MB_ERR_INVALID_CHARS,
        partial.data(),
        static_cast<int>(partial.size()),
        nullptr,
        0
    );
    if (result > 0) {
        return false;
    }
    const DWORD error = GetLastError();
    return error != ERROR_INVALID_FLAGS && error != ERROR_INVALID_PARAMETER;
}

std::string raw_from_code_page(unsigned int code_page, const std::wstring& wide) {
    if (wide.empty()) {
        return "";
    }

    const int length = WideCharToMultiByte(
        code_page,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        nullptr,
        0,
        nullptr,
        nullptr
    );
    if (length <= 0) {
        throw std::runtime_error("WideCharToMultiByte length failed");
    }

    std::string raw;
    raw.resize(static_cast<std::size_t>(length));
    if (WideCharToMultiByte(
            code_page,
            0,
            wide.data(),
            static_cast<int>(wide.size()),
            &raw[0],
            length,
            nullptr,
            nullptr
        )
        <= 0) {
        throw std::runtime_error("WideCharToMultiByte failed");
    }
    return raw;
}

void assert_code_page_decode(
    unsigned int code_page,
    const std::string& raw,
    const std::string& expected_utf8
) {
    if (!code_page_available(code_page)) {
        return;
    }
    TEST_ASSERT_EQ((utf8_from_windows_code_page_for_test(code_page, raw)), (expected_utf8));
}

void test_wide_to_utf8() {
    TEST_ASSERT_EQ((utf8_from_windows_wide_for_test(L"ascii")), ("ascii"));

    const unsigned int cjk_units[] = {0x4F60U, 0x597DU};
    TEST_ASSERT_EQ(
        (utf8_from_windows_wide_for_test(wide_from_units(cjk_units, 2U))),
        ("\xE4\xBD\xA0\xE5\xA5\xBD")
    );

    const unsigned int surrogate_pair[] = {0xD83DU, 0xDE00U};
    TEST_ASSERT_EQ(
        (utf8_from_windows_wide_for_test(wide_from_units(surrogate_pair, 2U))),
        ("\xF0\x9F\x98\x80")
    );

    const unsigned int unpaired_high[] = {'x', 0xD83DU, 'y'};
    TEST_ASSERT_EQ(
        (utf8_from_windows_wide_for_test(wide_from_units(unpaired_high, 3U))),
        ("x\xEF\xBF\xBD"
         "y")
    );

    const unsigned int unpaired_low[] = {'x', 0xDE00U, 'y'};
    TEST_ASSERT_EQ(
        (utf8_from_windows_wide_for_test(wide_from_units(unpaired_low, 3U))),
        ("x\xEF\xBF\xBD"
         "y")
    );
}

void test_utf8_to_wide() {
    TEST_ASSERT_EQ((win32_utf8::wide_from_utf8("ascii")), (L"ascii"));

    const std::wstring cjk = win32_utf8::wide_from_utf8("\xE4\xBD\xA0\xE5\xA5\xBD");
    TEST_ASSERT_EQ((cjk.size()), (2U));
    TEST_ASSERT_EQ((static_cast<unsigned int>(cjk[0])), (0x4F60U));
    TEST_ASSERT_EQ((static_cast<unsigned int>(cjk[1])), (0x597DU));

    const std::wstring supplementary = win32_utf8::wide_from_utf8("\xF0\x9F\x98\x80");
    TEST_ASSERT_EQ((supplementary.size()), (2U));
    TEST_ASSERT_EQ((static_cast<unsigned int>(supplementary[0])), (0xD83DU));
    TEST_ASSERT_EQ((static_cast<unsigned int>(supplementary[1])), (0xDE00U));
}

void assert_invalid_utf8(const std::string& value) {
    bool rejected = false;
    try {
        (void)win32_utf8::wide_from_utf8(value);
    } catch (const std::exception&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
}

void test_invalid_utf8_to_wide() {
    assert_invalid_utf8("\x80");
    assert_invalid_utf8("\xC0\xAF");
    assert_invalid_utf8("\xE0\x80\xAF");
    assert_invalid_utf8("\xED\xA0\x80");
    assert_invalid_utf8("\xF4\x90\x80\x80");
    assert_invalid_utf8("\xE4\xBD");
}

void test_code_page_decode() {
    assert_code_page_decode(936U, "\xC4\xE3\xBA\xC3", "\xE4\xBD\xA0\xE5\xA5\xBD");
    assert_code_page_decode(
        932U,
        "\x82\xB1\x82\xF1\x82\xC9\x82\xBF\x82\xCD",
        "\xE3\x81\x93\xE3\x82\x93"
        "\xE3\x81\xAB\xE3\x81\xA1"
        "\xE3\x81\xAF"
    );
    assert_code_page_decode(950U, "\xA7\x41\xA6\x6E", "\xE4\xBD\xA0\xE5\xA5\xBD");
    assert_code_page_decode(949U, "\xC7\xD1\xB1\xDB", "\xED\x95\x9C\xEA\xB8\x80");
}

void test_installed_code_pages_decode_high_bytes() {
    // Availability must not be inferred through the decoder under test: an
    // unsupported strict flag used to skip every installed NT 3.1 code page.
    for (const UINT code_page : {GetACP(), GetOEMCP()}) {
        const auto raw =
            raw_from_code_page(code_page, std::wstring(L"caf") + static_cast<wchar_t>(0x00e9U));
        wchar_t decoded[8] = {};
        const int length = MultiByteToWideChar(
            code_page,
            0U,
            raw.data(),
            static_cast<int>(raw.size()),
            decoded,
            8
        );
        TEST_ASSERT(length > 0);
        const auto expected = win32_utf8::utf8_from_wide(std::wstring(decoded, length));
        TEST_ASSERT_EQ((utf8_from_windows_code_page_for_test(code_page, raw)), (expected));
        std::string carry;
        TEST_ASSERT_EQ(
            (decode_console_output_for_test(code_page, 99999U, &carry, raw, true)),
            (expected)
        );
        TEST_ASSERT(carry.empty());
    }
}

void assert_decode_split_carry(
    unsigned int code_page,
    const std::string& first_byte,
    const std::string& second_byte,
    const std::string& expected_utf8
) {
    if (!code_page_available(code_page)) {
        return;
    }
    if (!code_page_detects_incomplete_sequences(code_page, first_byte)) {
        return;
    }

    std::string carry;
    TEST_ASSERT(
        decode_console_output_for_test(code_page, 1252U, &carry, first_byte, false).empty()
    );
    TEST_ASSERT_EQ((carry), (first_byte));
    TEST_ASSERT_EQ(
        (decode_console_output_for_test(code_page, 1252U, &carry, second_byte, false)),
        (expected_utf8)
    );
    TEST_ASSERT(carry.empty());
}

void assert_decode_split_chunks(
    unsigned int code_page,
    const std::vector<std::string>& chunks,
    const std::string& expected_utf8
) {
    if (!code_page_available(code_page)) {
        return;
    }
    TEST_ASSERT(!chunks.empty());
    if (!code_page_detects_incomplete_sequences(code_page, chunks.front())) {
        return;
    }

    std::string carry;
    for (std::size_t index = 0; index + 1U < chunks.size(); ++index) {
        TEST_ASSERT(
            decode_console_output_for_test(code_page, 1252U, &carry, chunks[index], false).empty()
        );
        TEST_ASSERT(!carry.empty());
    }

    TEST_ASSERT_EQ(
        (decode_console_output_for_test(code_page, 1252U, &carry, chunks.back(), false)),
        (expected_utf8)
    );
    TEST_ASSERT(carry.empty());
}

void test_decode_carry() {
    assert_decode_split_carry(936U, "\xC4", "\xE3", "\xE4\xBD\xA0");
    assert_decode_split_carry(932U, "\x82", "\xB1", "\xE3\x81\x93");
    assert_decode_split_carry(950U, "\xA4", "\xA4", "\xE4\xB8\xAD");
    assert_decode_split_carry(949U, "\xC7", "\xD1", "\xED\x95\x9C");
}

void test_utf8_stream_split_chunks() {
    const std::string three_byte[] = {"\xE4\xBD", "\xA0"};
    const std::string four_byte[] = {"\xF0", "\x9F\x98", "\x80"};

    std::string carry;
    TEST_ASSERT(decode_utf8_stream_for_test(&carry, three_byte[0], false).empty());
    TEST_ASSERT_EQ((carry), (three_byte[0]));
    TEST_ASSERT_EQ((decode_utf8_stream_for_test(&carry, three_byte[1], false)), ("\xE4\xBD\xA0"));
    TEST_ASSERT(carry.empty());

    TEST_ASSERT(decode_utf8_stream_for_test(&carry, four_byte[0], false).empty());
    TEST_ASSERT_EQ((carry), (four_byte[0]));
    TEST_ASSERT(decode_utf8_stream_for_test(&carry, four_byte[1], false).empty());
    TEST_ASSERT_EQ((carry), ("\xF0\x9F\x98"));
    TEST_ASSERT_EQ(
        (decode_utf8_stream_for_test(&carry, four_byte[2], false)),
        ("\xF0\x9F\x98\x80")
    );
    TEST_ASSERT(carry.empty());
}

void test_utf8_stream_preserves_valid_multibyte_sequences() {
    std::string carry;
    TEST_ASSERT_EQ(
        (decode_utf8_stream_for_test(
            &carry,
            "\xE6\xAD\xA3\xE5\x9C\xA8\xE4\xB8\x8B\xE8\xBD\xBD",
            false
        )),
        ("\xE6\xAD\xA3\xE5\x9C\xA8\xE4\xB8\x8B\xE8\xBD\xBD")
    );
    TEST_ASSERT(carry.empty());
    TEST_ASSERT_EQ(
        (decode_utf8_stream_for_test(
            &carry,
            "\xE2\x96\x92\xE2\x96\x92\xE2\x96\x92\xE2\x96\x92",
            false
        )),
        ("\xE2\x96\x92\xE2\x96\x92\xE2\x96\x92\xE2\x96\x92")
    );
    TEST_ASSERT(carry.empty());
}

void test_decode_carries_split_four_byte_code_page_sequence() {
    if (!code_page_available(54936U)) {
        return;
    }

    const unsigned int surrogate_pair[] = {0xD83DU, 0xDE00U};
    std::string raw;
    try {
        raw = raw_from_code_page(54936U, wide_from_units(surrogate_pair, 2U));
    } catch (const std::exception&) {
        return;
    }
    if (raw.size() != 4U) {
        return;
    }

    assert_decode_split_chunks(
        54936U,
        {raw.substr(0U, 2U), raw.substr(2U, 1U), raw.substr(3U)},
        "\xF0\x9F\x98\x80"
    );
}

void assert_decode_without_false_carry(
    unsigned int code_page,
    const std::string& raw,
    const std::string& expected_utf8
) {
    if (!code_page_available(code_page)) {
        return;
    }

    std::string carry;
    TEST_ASSERT_EQ(
        (decode_console_output_for_test(code_page, 1252U, &carry, raw, false)),
        (expected_utf8)
    );
    TEST_ASSERT(carry.empty());
}

void test_decode_complete_dbcs_character_does_not_carry_trail_byte() {
    assert_decode_without_false_carry(936U, "\xC4\xE3", "\xE4\xBD\xA0");
    assert_decode_without_false_carry(932U, "\x93\xFA", "\xE6\x97\xA5");
    assert_decode_without_false_carry(950U, "\xA4\xA4", "\xE4\xB8\xAD");
    assert_decode_without_false_carry(949U, "\xC7\xD1", "\xED\x95\x9C");
}

void test_dbcs_boundary_does_not_depend_on_strict_native_conversion() {
    CPINFO info = {};
    info.MaxCharSize = 2U;
    // The trail byte may itself be in the lead range. A forward scan from
    // the known character boundary must consume complete pairs before checking
    // whether the final byte is orphaned.
    info.LeadByte[0] = 0x81U;
    info.LeadByte[1] = 0x9FU;
    info.LeadByte[2] = 0xE0U;
    info.LeadByte[3] = 0xFCU;

    for (const unsigned int code_page : {932U, 936U, 949U, 950U, 1361U}) {
        TEST_ASSERT(uses_dbcs_byte_boundaries_for_test(code_page));
    }
    // These pages remain on their prior native boundary/conversion path; the
    // DBCS workaround does not generalize MaxCharSize into a byte-pair parser.
    for (const unsigned int code_page : {437U, 1252U, 54936U, 65001U, 50220U}) {
        TEST_ASSERT(!uses_dbcs_byte_boundaries_for_test(code_page));
    }

    TEST_ASSERT_EQ((complete_dbcs_prefix_for_test(info, "ascii\x81")), (5U));
    TEST_ASSERT_EQ((complete_dbcs_prefix_for_test(info, "\x81\x82")), (2U));
    TEST_ASSERT_EQ((complete_dbcs_prefix_for_test(info, "a\x81\x40\x82")), (3U));
    TEST_ASSERT_EQ((complete_dbcs_prefix_for_test(info, "\x81\x40\x82\x83")), (4U));

    std::string raw = "prefix\x81";
    std::string carry;
    carry_incomplete_dbcs_suffix_for_test(932U, info, &raw, &carry);
    TEST_ASSERT_EQ((raw), ("prefix"));
    TEST_ASSERT_EQ((carry), ("\x81"));
    raw = carry + "\x82";
    carry.clear();
    carry_incomplete_dbcs_suffix_for_test(932U, info, &raw, &carry);
    TEST_ASSERT_EQ((raw), ("\x81\x82"));
    TEST_ASSERT(carry.empty());

    raw = "prefix\x81";
    carry.clear();
    carry_incomplete_dbcs_suffix_for_test(50220U, info, &raw, &carry);
    TEST_ASSERT_EQ((raw), ("prefix\x81"));
    TEST_ASSERT(carry.empty());
}

void test_known_utf8_console_output_uses_internal_stream_decoder() {
    std::string carry;
    TEST_ASSERT(decode_console_output_for_test(65001U, 1252U, &carry, "\xE4\xBD", false).empty());
    TEST_ASSERT_EQ((carry), ("\xE4\xBD"));
    TEST_ASSERT_EQ(
        (decode_console_output_for_test(65001U, 1252U, &carry, "\xA0", false)),
        ("\xE4\xBD\xA0")
    );
    TEST_ASSERT(carry.empty());

    TEST_ASSERT_EQ(
        (decode_console_output_for_test(65001U, 1252U, &carry, "\xC0\xAF", true)),
        ("\xEF\xBF\xBD\xEF\xBF\xBD")
    );
    TEST_ASSERT(carry.empty());
}

void test_invalid_decode_fallback() {
    std::string carry;
    if (code_page_available(1252U)) {
        TEST_ASSERT_EQ(
            (decode_console_output_for_test(99999U, 1252U, &carry, "caf\xE9", true)),
            ("caf\xC3\xA9")
        );
        TEST_ASSERT(carry.empty());
    }

    TEST_ASSERT(decode_console_output_for_test(99999U, 99999U, &carry, "\xE4\xBD", false).empty());
    TEST_ASSERT_EQ((carry), ("\xE4\xBD"));
    TEST_ASSERT_EQ(
        (decode_console_output_for_test(99999U, 99999U, &carry, "\xA0 ok\xFF", true)),
        ("\xE4\xBD\xA0"
         " ok\xEF\xBF\xBD")
    );
    TEST_ASSERT(carry.empty());
}

void test_utf8_stream_decode_carry() {
    std::string carry;
    TEST_ASSERT(decode_utf8_stream_for_test(&carry, "\xED\x95", false).empty());
    TEST_ASSERT_EQ((carry), ("\xED\x95"));
    TEST_ASSERT_EQ((decode_utf8_stream_for_test(&carry, "\x9C", false)), ("\xED\x95\x9C"));
    TEST_ASSERT(carry.empty());
}

void test_utf8_stream_decode_flush_replaces_incomplete_suffix() {
    std::string carry;
    TEST_ASSERT(decode_utf8_stream_for_test(&carry, "\xED\x95", false).empty());
    TEST_ASSERT_EQ((carry), ("\xED\x95"));
    TEST_ASSERT_EQ((decode_utf8_stream_for_test(&carry, "", true)), ("\xEF\xBF\xBD"));
    TEST_ASSERT(carry.empty());
}

void test_utf8_stream_decode_replaces_invalid_scalar_sequences() {
    std::string carry;
    TEST_ASSERT_EQ(
        (decode_utf8_stream_for_test(&carry, "\xE0\x80\x80", false)),
        ("\xEF\xBF\xBD"
         "\xEF\xBF\xBD"
         "\xEF\xBF\xBD")
    );
    TEST_ASSERT(carry.empty());
    TEST_ASSERT_EQ(
        (decode_utf8_stream_for_test(&carry, "\xED\xA0\x80", false)),
        ("\xEF\xBF\xBD"
         "\xEF\xBF\xBD"
         "\xEF\xBF\xBD")
    );
    TEST_ASSERT(carry.empty());
    TEST_ASSERT_EQ(
        (decode_utf8_stream_for_test(&carry, "\xF4\x90\x80\x80", false)),
        ("\xEF\xBF\xBD"
         "\xEF\xBF\xBD"
         "\xEF\xBF\xBD"
         "\xEF\xBF\xBD")
    );
    TEST_ASSERT(carry.empty());
}

} // namespace

int main() {
    TEST_SUITE("console-output");
    winpty_filter_test::run();
    run_terminal_scanner_tests();
    test_wide_to_utf8();
    test_utf8_to_wide();
    test_invalid_utf8_to_wide();
    test_code_page_decode();
    test_installed_code_pages_decode_high_bytes();
    test_decode_carry();
    test_utf8_stream_split_chunks();
    test_utf8_stream_preserves_valid_multibyte_sequences();
    test_decode_carries_split_four_byte_code_page_sequence();
    test_decode_complete_dbcs_character_does_not_carry_trail_byte();
    test_dbcs_boundary_does_not_depend_on_strict_native_conversion();
    test_known_utf8_console_output_uses_internal_stream_decoder();
    test_invalid_decode_fallback();
    test_utf8_stream_decode_carry();
    test_utf8_stream_decode_flush_replaces_incomplete_suffix();
    test_utf8_stream_decode_replaces_invalid_scalar_sequences();
    return 0;
}
