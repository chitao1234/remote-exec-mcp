#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "platform/platform.h"

namespace test_assert {

inline unsigned long timeout_ms(unsigned long requested) {
    // Keep short negative assertions meaningful while allowing slow legacy
    // targets to lengthen ordinary readiness and worker handoffs globally.
    if (requested < 1000UL)
        return requested;
    const char* configured = std::getenv("REMOTE_EXEC_CPP_TEST_TIMEOUT_MS");
    if (configured == nullptr || configured[0] == '\0')
        return requested;
    char* end = nullptr;
    const auto value = std::strtoul(configured, &end, 10);
    return end != configured && *end == '\0' && value > requested ? value : requested;
}

inline bool wait_until_true(const std::atomic<bool>& value, unsigned long timeout_ms) {
    const std::uint64_t started = platform::monotonic_ms();
    const auto deadline = started + test_assert::timeout_ms(timeout_ms);
    while (platform::monotonic_ms() < deadline) {
        if (value.load()) {
            return true;
        }
        platform::sleep_ms(10UL);
    }
    return value.load();
}

inline void fail(const char* expression, const char* file, int line) {
    std::fprintf(stderr, "%s:%d: test assertion failed: %s\n", file, line, expression);
    std::fflush(stderr);
    std::abort();
}

inline void fail_message(const std::string& message, const char* file, int line) {
    std::fprintf(stderr, "%s:%d: test assertion failed: %s\n", file, line, message.c_str());
    std::fflush(stderr);
    std::abort();
}

inline void require(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        fail(expression, file, line);
    }
}

} // namespace test_assert

#define TEST_ASSERT(...)                                                                           \
    do {                                                                                           \
        ::test_assert::require(                                                                    \
            static_cast<bool>((__VA_ARGS__)),                                                      \
            #__VA_ARGS__,                                                                          \
            __FILE__,                                                                              \
            __LINE__                                                                               \
        );                                                                                         \
    } while (0)

#define TEST_FAIL_MESSAGE(message)                                                                 \
    do {                                                                                           \
        ::test_assert::fail_message((message), __FILE__, __LINE__);                                \
    } while (0)

#define TEST_RUN(...)                                                                              \
    do {                                                                                           \
        const char* test_name = #__VA_ARGS__;                                                      \
        std::fprintf(stderr, "[ RUN      ] %s\n", test_name);                                      \
        std::fflush(stderr);                                                                       \
        __VA_ARGS__;                                                                               \
        std::fprintf(stderr, "[       OK ] %s\n", test_name);                                      \
        std::fflush(stderr);                                                                       \
    } while (0)
