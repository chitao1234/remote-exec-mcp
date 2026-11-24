#pragma once

#include <string>
#include <vector>

#include "core/terminal_scanner.h"
#include "test_assert.h"

namespace terminal_scanner_test {

struct Result {
    std::string text;
    std::string controls;
    std::string actions;
    std::vector<std::string> parameters;
};

inline void consume(TerminalScanner& scanner, const std::string& input, Result& result) {
    for (std::size_t i = 0U; i < input.size(); ++i) {
        const unsigned char byte = static_cast<unsigned char>(input[i]);
        switch (scanner.push(byte)) {
        case TerminalScanner::Token::Text:
            result.text.push_back(static_cast<char>(byte));
            break;
        case TerminalScanner::Token::Control:
            result.controls.push_back(static_cast<char>(byte));
            break;
        case TerminalScanner::Token::Csi:
            result.actions.push_back(static_cast<char>(byte));
            result.parameters.push_back(scanner.parameters());
            break;
        case TerminalScanner::Token::None:
            break;
        }
        TEST_ASSERT(scanner.parameters().size() <= TerminalScanner::MAX_CSI_BYTES);
    }
}

inline void assert_all_splits_strip(const std::string& input, const std::string& expected) {
    for (std::size_t split = 0U; split <= input.size(); ++split) {
        TerminalScanner scanner;
        Result result;
        consume(scanner, input.substr(0U, split), result);
        consume(scanner, input.substr(split), result);
        TEST_ASSERT_EQ((result.text), (expected));
        TEST_ASSERT(result.actions.empty());
    }
}

} // namespace terminal_scanner_test

inline void run_terminal_scanner_tests() {
    using namespace terminal_scanner_test;
    assert_all_splits_strip("before\x1bPpayload\\still-hidden\x1b\\after", "beforeafter");
    assert_all_splits_strip("before\x1bXpayload\\still-hidden\x1b\\after", "beforeafter");
    assert_all_splits_strip("before\x1b^payload\\still-hidden\x1b\\after", "beforeafter");
    assert_all_splits_strip("before\x1b_payload\\still-hidden\x1b\\after", "beforeafter");
    assert_all_splits_strip("before\x1bPpayload\x07still-hidden\x1b\\after", "beforeafter");
    assert_all_splits_strip(
        "before\x1b]title\\still-title\x07"
        "after",
        "beforeafter"
    );
    assert_all_splits_strip("before\x1b]title\x1bxstill-title\x1b\\after", "beforeafter");
    assert_all_splits_strip("before\x1b]title\x1b\x1b\\after", "beforeafter");
    assert_all_splits_strip("before\x1b(0after", "beforeafter");

    const std::string query = "before\x1b[6nafter";
    for (std::size_t split = 0U; split <= query.size(); ++split) {
        TerminalScanner scanner;
        Result result;
        consume(scanner, query.substr(0U, split), result);
        consume(scanner, query.substr(split), result);
        TEST_ASSERT_EQ((result.text), ("beforeafter"));
        TEST_ASSERT_EQ((result.actions), ("n"));
        TEST_ASSERT_EQ((result.parameters), (std::vector<std::string>(1U, "6")));
    }

    TerminalScanner scanner;
    Result result;
    consume(scanner, "\x1b[", result);
    // Incomplete sequences remain bounded across arbitrarily many input chunks.
    for (unsigned i = 0U; i < 1024U; ++i)
        consume(scanner, std::string(97U, '5'), result);
    consume(scanner, "nnormal\x1b[6n", result);
    TEST_ASSERT_EQ((result.text), ("normal"));
    TEST_ASSERT_EQ((result.actions), ("n"));
    TEST_ASSERT_EQ((result.parameters), (std::vector<std::string>(1U, "6")));

    for (std::size_t extra = 0U; extra <= 1U; ++extra) {
        TerminalScanner bounded;
        Result boundary;
        const std::string parameters =
            std::string(TerminalScanner::MAX_CSI_BYTES - 1U + extra, '0') + "6";
        consume(bounded, "\x1b[" + parameters + "ntext", boundary);
        TEST_ASSERT_EQ((boundary.text), ("text"));
        TEST_ASSERT_EQ((boundary.actions), ((extra == 0U ? "n" : "")));
        TEST_ASSERT_EQ(
            (boundary.parameters),
            ((extra == 0U ? std::vector<std::string>(1U, parameters) : std::vector<std::string>()))
        );
    }

    const unsigned char recovery[] = {0x1bU, 0x18U, 0x1aU};
    for (std::size_t i = 0U; i < sizeof(recovery); ++i) {
        TerminalScanner pending;
        Result recovered;
        consume(pending, "\x1b[" + std::string(1024U, '9'), recovered);
        consume(pending, std::string(1U, static_cast<char>(recovery[i])), recovered);
        consume(pending, recovery[i] == 0x1bU ? "[6ntext" : "text\x1b[6n", recovered);
        TEST_ASSERT_EQ((recovered.text), ("text"));
        TEST_ASSERT_EQ((recovered.actions), ("n"));
        TEST_ASSERT_EQ((recovered.parameters), (std::vector<std::string>(1U, "6")));
    }
}
