#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "core/id_tlv_extensions.h"
#include "core/id_tlv_extensions_json.h"
#include "test_assert.h"

namespace {
using namespace remote_exec::id_tlv;
std::vector<std::uint8_t> hex(const std::string& text) {
    std::istringstream words(text);
    std::string word;
    std::vector<std::uint8_t> bytes;
    while (words >> word)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(word, nullptr, 16)));
    return bytes;
}
void vectors(const std::string& path) {
    std::ifstream input(path.c_str());
    TEST_ASSERT(input);
    std::string line;
    while (std::getline(input, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream parts(line);
        std::string name, encoded, canonical;
        std::getline(parts, name, '|');
        std::getline(parts, encoded, '|');
        std::getline(parts, canonical);
        const auto bytes = hex(encoded);
        Extensions value;
        std::string error;
        if (name.compare(0U, 8U, "invalid_") == 0) {
            TEST_ASSERT(!decode(bytes, &value, 0U, &error));
        } else {
            TEST_ASSERT(decode(bytes, &value, 0U, &error));
            TEST_ASSERT(encode(value, 0U) == hex(canonical));
        }
    }
}
void constructors_and_adapters() {
    Json json = {
        {"null", nullptr},
        {"bool", true},
        {"uint", std::numeric_limits<std::uint64_t>::max()},
        {"sint", std::numeric_limits<std::int64_t>::min()},
        {"float", 1.5},
        {"text", "中文"},
        {"array", Json::array({true, Json{{"x", 1}}})}
    };
    Extensions map;
    std::string error;
    TEST_ASSERT(extension_json::from_json_object(json, &map, &error));
    TEST_ASSERT(extension_json::to_json(map) == json);
    TEST_ASSERT(
        extension_json::to_json(ExtensionValue::bytes({0U, 255U}))["$id_tlv"]["payload"]
        == Json::array({0, 255})
    );
    TEST_ASSERT(
        extension_json::to_json(
            ExtensionValue::float64(std::numeric_limits<double>::quiet_NaN())
        )["$id_tlv"]["kind"]
        == 4U
    );
    ExtensionValue future;
    const std::vector<std::uint8_t> payload = {1U, 2U, 3U};
    TEST_ASSERT(
        ExtensionValue::from_raw(200U, View{payload.data(), payload.size()}, &future, &error)
    );
    ExtensionValue copy;
    TEST_ASSERT(decode(encode(future, 0U), &copy, 0U, &error) && copy == future);
    std::vector<std::uint8_t> nested;
    std::uint8_t kind = 0U;
    for (unsigned depth = 0U; depth < 66U; ++depth) {
        std::vector<std::uint8_t> next = {1U, kind};
        write_uvarint(&next, nested.size());
        next.insert(next.end(), nested.begin(), nested.end());
        nested = std::move(next);
        kind = 7U;
    }
    TEST_ASSERT(
        !ExtensionValue::from_raw(kind, View{nested.data(), nested.size()}, &future, &error)
    );
    Extensions ordered;
    for (const auto& key : {"中", "é", "z", "", "a"})
        ordered.set(key, ExtensionValue::null());
    std::vector<std::string> keys;
    for (const auto& entry : ordered.entries())
        keys.push_back(entry.first);
    TEST_ASSERT(keys == std::vector<std::string>({"", "a", "z", "é", "中"}));
}
} // namespace
int main(int argc, char** argv) {
    TEST_ASSERT(argc == 2);
    vectors(argv[1]);
    constructors_and_adapters();
}
