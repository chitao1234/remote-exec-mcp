#include <string>

#include "core/text_utils.h"
#include "test_assert.h"
#include "test_contract_fixtures.h"
#include "test_winpty_output_filter.h"

int main() {
    TEST_SUITE("canonical-text");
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
