#pragma once

#include <string>

#include "exec/winpty_output_filter.h"
#include "test_assert.h"
#include "test_contract_fixtures.h"

namespace winpty_filter_test {

inline void test_winpty_output_filter_strips_winpty_control_sequences() {
    WinptyOutputFilter filter;
    TEST_ASSERT_EQ(
        (filter_winpty_output_for_test(
            &filter,
            "\x1b[0m\x1b[0Khello\x1b[0K\x1b[?25l\r\n\x1b[0K\x1b[?25h"
        )),
        ("hello\n")
    );
    TEST_ASSERT(drain_winpty_output_for_test(&filter).empty());
}

inline void test_winpty_output_filter_strips_osc_title_sequences() {
    WinptyOutputFilter filter;
    TEST_ASSERT_EQ(
        (filter_winpty_output_for_test(
            &filter,
            "\x1b]0;C:\\Windows\\system32\\cmd.exe\x07hello \r\n"
        )),
        ("hello\n")
    );
    TEST_ASSERT(drain_winpty_output_for_test(&filter).empty());
}

inline void test_winpty_output_filter_handles_split_escape_sequences() {
    WinptyOutputFilter filter;
    TEST_ASSERT_EQ((filter_winpty_output_for_test(&filter, "before\x1b[")), ("before"));
    TEST_ASSERT_EQ((filter_winpty_output_for_test(&filter, "0Kafter")), ("\nbeforeafter"));
    TEST_ASSERT(drain_winpty_output_for_test(&filter).empty());
}

inline void test_winpty_output_filter_applies_backspace_to_utf8_codepoints() {
    WinptyOutputFilter filter;
    TEST_ASSERT_EQ(
        (filter_winpty_output_for_test(&filter, "\xE4\xBD\xA0\xE5\xA5\xBD\x08!\r\n")),
        ("\xE4\xBD\xA0!\n")
    );
}

inline void test_winpty_output_filter_preserves_blank_lines() {
    WinptyOutputFilter filter;
    TEST_ASSERT_EQ(
        (filter_winpty_output_for_test(&filter, "one\r\n\r\ntwo\r\n")),
        ("one\n\ntwo\n")
    );
    TEST_ASSERT(drain_winpty_output_for_test(&filter).empty());
}

inline void test_winpty_output_filter_keeps_closed_rows_separate() {
    WinptyOutputFilter filter;
    const std::string first(80U, 'a');
    const std::string input = first + "\r\nsecond\r\n";

    TEST_ASSERT_EQ((filter_winpty_output_for_test(&filter, input)), (first + "\nsecond\n"));
    TEST_ASSERT(drain_winpty_output_for_test(&filter).empty());
}

inline void test_winpty_output_filter_debounces_touched_rows() {
    WinptyOutputFilter filter(100UL, 500UL);
    TEST_ASSERT(filter_winpty_output_at_for_test(&filter, "hello", 1000U).empty());
    TEST_ASSERT(flush_winpty_output_due_for_test(&filter, 1099U).empty());
    TEST_ASSERT_EQ((flush_winpty_output_due_for_test(&filter, 1100U)), ("hello"));
    TEST_ASSERT(drain_winpty_output_for_test(&filter).empty());
}

inline void test_winpty_output_filter_debounce_uses_latest_repaint() {
    WinptyOutputFilter filter(100UL, 500UL);
    TEST_ASSERT(
        filter_winpty_output_at_for_test(&filter, "prompt>echo hello\x1b[116Ghell\r\no", 1000U)
            .empty()
    );
    TEST_ASSERT(flush_winpty_output_due_for_test(&filter, 1050U).empty());
    TEST_ASSERT(filter_winpty_output_at_for_test(
                    &filter,
                    "\r\x1b[1Aprompt>echo hello\x1b[0K\r\nhello",
                    1050U
    )
                    .empty());
    TEST_ASSERT(flush_winpty_output_due_for_test(&filter, 1149U).empty());

    const std::string emitted = flush_winpty_output_due_for_test(&filter, 1150U);
    TEST_ASSERT_EQ((emitted), ("prompt>echo hello\nhello"));
}

inline void test_winpty_output_filter_debounce_drain_flushes_immediately() {
    WinptyOutputFilter filter(1000UL, 2000UL);
    TEST_ASSERT(filter_winpty_output_at_for_test(&filter, "prompt:", 1000U).empty());
    TEST_ASSERT_EQ((drain_winpty_output_for_test(&filter)), ("prompt:"));
}

inline void test_winpty_output_filter_does_not_finalize_partial_rows_on_flush_due() {
    WinptyOutputFilter filter(150UL, 500UL);
    TEST_ASSERT(
        filter_winpty_output_at_for_test(&filter, "prompt>echo hello\x1b[116Ghell\r\no", 1000U)
            .empty()
    );
    TEST_ASSERT(flush_winpty_output_due_for_test(&filter, 1100U).empty());
    TEST_ASSERT(filter_winpty_output_at_for_test(
                    &filter,
                    "\r\x1b[1Aprompt>echo hello\x1b[0K\r\nhello\r\n",
                    1150U
    )
                    .empty());
    TEST_ASSERT(flush_winpty_output_due_for_test(&filter, 1299U).empty());
    const std::string actual =
        flush_winpty_output_due_for_test(&filter, 1300U) + drain_winpty_output_for_test(&filter);
    TEST_ASSERT_EQ((actual), ("prompt>echo hello\nhello\n"));
}

inline void test_winpty_output_filter_bounds_cursor_arithmetic() {
    const std::string sequences[] = {
        "\x1b[2147483647C\x1b[C\x1b[1K\r",
        "\x1b[2147483648A",
        "\x1b[2147483647B\x1b[B\x1b[1J\x1b[H",
        "\x1b[2147483647B\x1b[J\x1b[H",
        "\x1b[999999999999999999999999999999999C\x1b[999999999999999999999999999999999D",
        "\x1b[999999999999999999999999999999999B\x1b[999999999999999999999999999999999A",
    };
    for (std::size_t i = 0; i < sizeof(sequences) / sizeof(sequences[0]); ++i) {
        WinptyOutputFilter filter;
        TEST_ASSERT_EQ((filter_winpty_output_for_test(&filter, sequences[i] + "ok")), ("ok"));
    }
}

inline void test_winpty_output_filter_erases_only_stored_cells() {
    WinptyOutputFilter filter;
    TEST_ASSERT_EQ((filter_winpty_output_for_test(&filter, "text")), ("text"));
    TEST_ASSERT_EQ((filter_winpty_output_for_test(&filter, "\x1b[2147483647C\x1b[1K")), ("\n"));
    TEST_ASSERT_EQ((filter_winpty_output_for_test(&filter, "\rreplacement")), ("replacement"));
}

inline void test_winpty_string_controls_at_every_split() {
    const std::string input = "before\x1bPpayload\\hidden\x1b\\after\x1b]title\x07!\r\n";
    for (std::size_t split = 0U; split <= input.size(); ++split) {
        WinptyOutputFilter filter(100UL, 500UL);
        TEST_ASSERT(filter.filter_chunk_at(input.substr(0U, split), 1000U).empty());
        TEST_ASSERT(filter.filter_chunk_at(input.substr(split), 1000U).empty());
        TEST_ASSERT_EQ((filter.drain_pending()), ("beforeafter!\n"));
    }
}

inline void test_winpty_overlong_csi_does_not_move_cursor() {
    WinptyOutputFilter filter(100UL, 500UL);
    TEST_ASSERT(filter.filter_chunk_at("before\x1b[", 1000U).empty());
    for (unsigned i = 0U; i < 1024U; ++i)
        TEST_ASSERT(filter.filter_chunk_at(std::string(97U, '9'), 1000U).empty());
    TEST_ASSERT(filter.filter_chunk_at("Gafter\r\n", 1000U).empty());
    TEST_ASSERT_EQ((filter.drain_pending()), ("beforeafter\n"));
}

inline void shared_contracts() {
    const auto fixture = test_contract::load_contract_fixture("winpty_output_filter.json");
    for (const auto& test : fixture.at("cases")) {
        const auto input = test.at("input").get<std::string>();
        for (std::size_t split = 0U; split <= input.size(); ++split) {
            // Capture decoding passes complete UTF-8 strings to the renderer.
            if (split < input.size() && (static_cast<unsigned char>(input[split]) & 0xc0U) == 0x80U)
                continue;
            WinptyOutputFilter filter(100UL, 500UL);
            auto actual = filter.filter_chunk_at(input.substr(0U, split), 1000U);
            actual += filter.filter_chunk_at(input.substr(split), 1000U);
            actual += filter.drain_pending();
            TEST_ASSERT_EQ((actual), (test.at("expected").get<std::string>()));
        }
    }
}

inline void long_history_is_published_before_eviction() {
    for (unsigned long debounce = 0UL; debounce <= 100UL; debounce += 100UL) {
        WinptyOutputFilter filter(debounce, 500UL);
        std::string input, expected;
        for (unsigned row = 0U; row < 9007U; ++row) {
            const auto line = "row-" + std::to_string(row);
            input += line + "\r\n";
            expected += line + "\n";
        }
        auto actual = filter.filter_chunk_at(input, 1000U);
        actual += filter.drain_pending();
        TEST_ASSERT_EQ((actual), (expected));
        TEST_ASSERT_EQ((filter.retained_rows_for_test()), (3000U));
        TEST_ASSERT(filter.retained_cells_for_test() < 30000U);
        actual = filter.filter_chunk_at("\x1b[1A\rnew\x1b[K\r\n", 2000U);
        actual += filter.drain_pending();
        TEST_ASSERT_EQ((actual), ("new\n"));
    }
    WinptyOutputFilter filter(100UL, 500UL);
    std::string actual, expected;
    for (unsigned row = 0U; row < 9000U; ++row) {
        actual += filter.filter_chunk_at("x\r\n", row);
        expected += "x\n";
        TEST_ASSERT(filter.retained_rows_for_test() <= 3000U);
    }
    actual += filter.drain_pending();
    TEST_ASSERT_EQ((actual), (expected));
}

inline void run() {
    shared_contracts();
    long_history_is_published_before_eviction();
    test_winpty_output_filter_strips_winpty_control_sequences();
    test_winpty_output_filter_strips_osc_title_sequences();
    test_winpty_output_filter_handles_split_escape_sequences();
    test_winpty_output_filter_applies_backspace_to_utf8_codepoints();
    test_winpty_output_filter_preserves_blank_lines();
    test_winpty_output_filter_keeps_closed_rows_separate();
    test_winpty_output_filter_debounces_touched_rows();
    test_winpty_output_filter_debounce_uses_latest_repaint();
    test_winpty_output_filter_debounce_drain_flushes_immediately();
    test_winpty_output_filter_does_not_finalize_partial_rows_on_flush_due();
    test_winpty_output_filter_bounds_cursor_arithmetic();
    test_winpty_output_filter_erases_only_stored_cells();
    test_winpty_string_controls_at_every_split();
    test_winpty_overlong_csi_does_not_move_cursor();
}

} // namespace winpty_filter_test
