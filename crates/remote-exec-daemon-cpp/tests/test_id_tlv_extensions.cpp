#include <cstdlib>
#include <fstream>
#include <new>
#include <sstream>
#include <string>
#include <vector>

#include "core/id_tlv_extensions.h"
#include "core/id_tlv_extensions_json.h"
#include "test_assert.h"

// This standalone test is single-threaded. Observe real allocations during a
// decode instead of only asserting the reservation helper's chosen number.
namespace allocation_probe {
bool active = false;
std::size_t largest = 0U;
class Capture {
public:
    Capture() {
        TEST_ASSERT(!active);
        largest = 0U;
        active = true;
    }
    ~Capture() { active = false; }
};
} // namespace allocation_probe

void* operator new(std::size_t size) {
    if (allocation_probe::active)
        allocation_probe::largest = std::max(allocation_probe::largest, size);
    if (void* pointer = std::malloc(size ? size : 1U))
        return pointer;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {
    return ::operator new(size);
}
// Keep GCC from diagnosing the instrumented malloc/free replacement as a
// mismatched user new/delete pair after inlining it into standard containers.
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void operator delete(void* pointer) noexcept {
    std::free(pointer);
}
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void operator delete[](void* pointer) noexcept {
    std::free(pointer);
}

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
void counted_collections_reserve_only_a_small_initial_allocation() {
    const std::size_t count = 65536U;
    std::vector<std::uint8_t> bytes;
    write_uvarint(&bytes, count);
    const auto prefix = bytes.size();
    bytes.resize(prefix + count, 0U);
    using Element = std::array<std::uint8_t, 64U>;
    std::vector<Element> decoded(1U);
    std::string error;
    {
        allocation_probe::Capture capture;
        TEST_ASSERT(!decode(bytes, &decoded, 0U, &error));
        TEST_ASSERT(allocation_probe::largest <= 128U * 1024U);
    }
    // A failed parse does not publish a partial collection to its caller.
    TEST_ASSERT(decoded.size() == 1U);

    bytes.resize(prefix + count * 3U, 0U);
    bytes[prefix] = 1U;
    bytes[prefix + 1U] = 0xffU; // Invalid first key after a plausible map count.
    ExtensionValue value;
    {
        allocation_probe::Capture capture;
        TEST_ASSERT(!ExtensionValue::from_raw(
            static_cast<std::uint8_t>(remote_exec::contract::ExtensionKind::Map),
            View{bytes.data(), bytes.size()},
            &value,
            &error
        ));
        TEST_ASSERT(allocation_probe::largest <= 256U * 1024U);
    }
}

void valid_collections_grow_past_the_initial_reservation() {
    using Element = std::array<std::uint8_t, 64U>;
    std::vector<Element> expected(8192U);
    for (std::size_t i = 0U; i < expected.size(); ++i)
        expected[i].fill(static_cast<std::uint8_t>(i));
    std::vector<Element> decoded;
    std::string error;
    TEST_ASSERT(decode(encode(expected, 0U), &decoded, 0U, &error));
    TEST_ASSERT(decoded == expected);

    Extensions map;
    for (std::size_t i = 0U; i < 8192U; ++i)
        map.set("key-" + std::to_string(i), ExtensionValue::null());
    const auto bytes = encode(map, 0U);
    ExtensionValue canonical;
    TEST_ASSERT(
        ExtensionValue::from_raw(
            static_cast<std::uint8_t>(remote_exec::contract::ExtensionKind::Map),
            View{bytes.data(), bytes.size()},
            &canonical,
            &error
        )
    );
    TEST_ASSERT(canonical.payload() == bytes);
    Extensions copy;
    TEST_ASSERT(decode(bytes, &copy, 0U, &error));
    TEST_ASSERT(copy == map);
}
} // namespace
int main(int argc, char** argv) {
    TEST_ASSERT(argc == 2);
    vectors(argv[1]);
    constructors_and_adapters();
    counted_collections_reserve_only_a_small_initial_allocation();
    valid_collections_grow_past_the_initial_reservation();
}
