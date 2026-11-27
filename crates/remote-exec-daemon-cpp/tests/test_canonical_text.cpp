#include <string>
#include <vector>

#include "core/text_utils.h"
#include "exec/utf8_stream_decode.h"
#include "test_assert.h"
#include "test_contract_fixtures.h"
#include "test_winpty_output_filter.h"

namespace {

void test_utf8_stream_decode_at_every_chunk_boundary() {
    struct Case {
        std::string input;
        std::string expected;
    };
    const Case cases[] = {
        {"plain ASCII", "plain ASCII"},
        {std::string("A\xC2\xA2\xE4\xBD\xA0\xF0\x9F\x8C\x8D!"),
         std::string("A\xC2\xA2\xE4\xBD\xA0\xF0\x9F\x8C\x8D!")},
        {std::string("\xE0\x80\x80"), std::string("\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD")},
        {std::string("\xED\xA0\x80"), std::string("\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD")},
        {std::string("before\xF0\x9F"), std::string("before\xEF\xBF\xBD")},
    };

    for (const auto& test : cases) {
        for (std::size_t split = 0U; split <= test.input.size(); ++split) {
            std::string carry;
            std::string actual = utf8_stream_decode::decode_utf8_stream_chunk(
                &carry,
                test.input.substr(0U, split),
                false
            );
            actual += utf8_stream_decode::decode_utf8_stream_chunk(
                &carry,
                test.input.substr(split),
                false
            );
            actual += utf8_stream_decode::decode_utf8_stream_chunk(&carry, "", true);
            TEST_ASSERT_EQ((actual), (test.expected));
            TEST_ASSERT(carry.empty());
        }
    }

    std::string aliased = "owned input";
    TEST_ASSERT_EQ(
        (utf8_stream_decode::decode_utf8_stream_chunk(&aliased, aliased, false)),
        ("owned input")
    );
    TEST_ASSERT(aliased.empty());
}

void test_owned_canonical_text_at_every_split() {
    const Json& cases = test_contract::canonicalization_cases().at("cases");
    for (const auto& test : cases) {
        const auto input = test.at("input").get<std::string>();
        const auto expected = test.at("expected").get<std::string>();
        for (std::size_t split = 0U; split <= input.size(); ++split) {
            CanonicalTextFilter filter;
            std::string actual = filter.push(input.substr(0U, split));
            actual += filter.push(input.substr(split));
            actual += filter.finish();
            TEST_ASSERT_EQ(actual, expected);
        }
    }
}

} // namespace

int main() {
    TEST_SUITE("canonical-text");
    test_utf8_stream_decode_at_every_chunk_boundary();
    test_owned_canonical_text_at_every_split();
    winpty_filter_test::run();
    const Json& cases = test_contract::canonicalization_cases().at("cases");
    for (Json::const_iterator it = cases.begin(); it != cases.end(); ++it) {
        CanonicalTextFilter filter;
        const std::string input = it->at("input").get<std::string>();
        const std::string expected = it->at("expected").get<std::string>();
        std::string actual = filter.push(input);
        actual += filter.finish();
        TEST_ASSERT_EQ((actual), (expected));
    }
    return 0;
}
