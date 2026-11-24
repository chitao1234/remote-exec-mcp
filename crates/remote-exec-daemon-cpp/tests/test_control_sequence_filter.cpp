#include "test_assert.h"
#include "test_terminal_scanner.h"

#include <string>

#include "exec/control_sequence_filter.h"

namespace {

std::string filter_text(ControlSequenceFilter* filter, const std::string& chunk) {
    return filter->filter_chunk(chunk).output;
}

void test_strips_sgr_and_osc_sequences() {
    ControlSequenceFilter filter;
    const std::string output =
        filter_text(&filter, "\x1b[0m\x1b[0Khello\x1b[0K\x1b[?25l\r\n\x1b]0;title\x07\x1b[?25h");
    TEST_ASSERT_EQ((output), ("hello\r\n"));
    TEST_ASSERT(filter.drain_pending().empty());
}

void test_preserves_common_text_controls() {
    ControlSequenceFilter filter;
    TEST_ASSERT_EQ((filter_text(&filter, "one\rtwo\nthree\tfour")), ("one\rtwo\nthree\tfour"));
}

void test_backspace_removes_one_utf8_codepoint() {
    ControlSequenceFilter filter;
    TEST_ASSERT_EQ((filter_text(&filter, "\xe4\xbd\xa0\xe5\xa5\xbd\x08!")), ("\xe4\xbd\xa0!"));
}

void test_split_csi_query_is_answered() {
    ControlSequenceFilter filter;
    TEST_ASSERT_EQ((filter_text(&filter, "before\x1b[")), ("before"));

    const ControlSequenceResult result = filter.filter_chunk("6nafter");
    TEST_ASSERT_EQ((result.output), ("after"));
    TEST_ASSERT_EQ((result.response), ("\x1b[1;1R"));
}

void test_device_status_query_is_answered() {
    ControlSequenceFilter filter;
    const ControlSequenceResult result = filter.filter_chunk("before\x1b[5nafter");
    TEST_ASSERT_EQ((result.output), ("beforeafter"));
    TEST_ASSERT_EQ((result.response), ("\x1b[0n"));
}

void test_split_osc_sequence_is_stripped() {
    ControlSequenceFilter filter;
    TEST_ASSERT_EQ((filter_text(&filter, "before\x1b]0;title")), ("before"));
    TEST_ASSERT_EQ(
        (filter_text(
            &filter,
            "\x07"
            "after"
        )),
        ("after")
    );
}

void test_string_controls_and_queries_at_every_split() {
    const std::string input = "before\x1bPpayload\\hidden\x1b\\after\x1b]title\x07!\x1b[6n";
    for (std::size_t split = 0U; split <= input.size(); ++split) {
        ControlSequenceFilter filter;
        const auto first = filter.filter_chunk(input.substr(0U, split));
        const auto second = filter.filter_chunk(input.substr(split));
        TEST_ASSERT_EQ((first.output + second.output), ("beforeafter!"));
        TEST_ASSERT_EQ((first.response + second.response), ("\x1b[1;1R"));
    }
}

void test_overlong_csi_is_discarded_before_query_dispatch() {
    ControlSequenceFilter filter;
    TEST_ASSERT_EQ((filter.filter_chunk("before\x1b[").output), ("before"));
    for (unsigned i = 0U; i < 1024U; ++i) {
        const auto result = filter.filter_chunk(std::string(97U, '0'));
        TEST_ASSERT(result.output.empty() && result.response.empty());
    }
    const auto result = filter.filter_chunk("6nafter\x1b[5n");
    TEST_ASSERT_EQ((result.output), ("after"));
    TEST_ASSERT_EQ((result.response), ("\x1b[0n"));
}

} // namespace

int main() {
    TEST_SUITE("control-sequence-filter");
    run_terminal_scanner_tests();
    test_string_controls_and_queries_at_every_split();
    test_overlong_csi_is_discarded_before_query_dispatch();
    test_strips_sgr_and_osc_sequences();
    test_preserves_common_text_controls();
    test_backspace_removes_one_utf8_codepoint();
    test_split_csi_query_is_answered();
    test_device_status_query_is_answered();
    test_split_osc_sequence_is_stripped();
    return 0;
}
