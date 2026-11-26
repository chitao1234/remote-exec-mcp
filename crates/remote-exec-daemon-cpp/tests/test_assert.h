#pragma once
#include "platform/platform_macro.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "platform/platform.h"
#include "platform/socket.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include "platform/win32_socket_compat.h"
#include <windows.h>
#endif

namespace test_assert {

typedef std::chrono::steady_clock Clock;

static const unsigned long DEFAULT_TEST_TIMEOUT_MS = 15000UL;

inline std::uint64_t monotonic_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
            .count()
    );
}

inline unsigned long timeout_ms(unsigned long requested) {
    // Keep short negative assertions meaningful while allowing slow legacy
    // targets to lengthen ordinary readiness and worker handoffs globally.
    if (requested < 1000UL)
        return requested;
    unsigned long effective =
        requested < DEFAULT_TEST_TIMEOUT_MS ? DEFAULT_TEST_TIMEOUT_MS : requested;
    const char* configured = std::getenv("REMOTE_EXEC_CPP_TEST_TIMEOUT_MS");
    if (configured == nullptr || configured[0] == '\0')
        return effective;
    char* end = nullptr;
    const auto value = std::strtoul(configured, &end, 10);
    if (end != configured && *end == '\0' && value > effective)
        effective = value;
    return effective;
}

inline bool reduced_mux_profile_enabled() {
    const char* profile = std::getenv("REMOTE_EXEC_CPP_MUX_TEST_PROFILE");
    return profile != nullptr && std::string(profile) == "REDUCED";
}

struct ActiveContext {
    ActiveContext()
        : suite_name(nullptr), suite_started_ms(0U), test_name(nullptr), phase(nullptr),
          started_ms(0U) {}

    std::atomic<const char*> suite_name;
    std::atomic<std::uint64_t> suite_started_ms;
    std::atomic<const char*> test_name;
    std::atomic<const char*> phase;
    std::atomic<std::uint64_t> started_ms;
};

inline ActiveContext& active_context() {
    static ActiveContext context;
    return context;
}

class TestScope {
public:
    explicit TestScope(const char* test_name)
        : context_(active_context()), previous_test_(context_.test_name.load()),
          previous_phase_(context_.phase.load()), previous_start_(context_.started_ms.load()),
          started_ms_(monotonic_ms()) {
        context_.test_name.store(test_name);
        context_.phase.store(test_name);
        context_.started_ms.store(started_ms_);
        std::fprintf(stderr, "[ RUN      ] %s\n", test_name);
        std::fflush(stderr);
    }

    ~TestScope() {
        std::fprintf(
            stderr,
            "[       OK ] %s (%llu ms)\n",
            context_.test_name.load(),
            static_cast<unsigned long long>(elapsed_ms())
        );
        std::fflush(stderr);
        context_.test_name.store(previous_test_);
        context_.phase.store(previous_phase_);
        context_.started_ms.store(previous_start_);
    }

    std::uint64_t elapsed_ms() const { return monotonic_ms() - started_ms_; }

private:
    ActiveContext& context_;
    const char* previous_test_;
    const char* previous_phase_;
    std::uint64_t previous_start_;
    std::uint64_t started_ms_;
};

class SuiteScope {
public:
    explicit SuiteScope(const char* suite_name)
        : context_(active_context()), previous_suite_(context_.suite_name.load()),
          previous_started_(context_.suite_started_ms.load()) {
        context_.suite_name.store(suite_name);
        context_.suite_started_ms.store(monotonic_ms());
    }

    ~SuiteScope() {
        context_.suite_name.store(previous_suite_);
        context_.suite_started_ms.store(previous_started_);
    }

private:
    ActiveContext& context_;
    const char* previous_suite_;
    std::uint64_t previous_started_;
};

class PhaseScope {
public:
    explicit PhaseScope(const char* phase)
        : context_(active_context()), previous_phase_(context_.phase.load()) {
        context_.phase.store(phase);
    }

    ~PhaseScope() { context_.phase.store(previous_phase_); }

private:
    ActiveContext& context_;
    const char* previous_phase_;
};

namespace detail {

template <typename T>
inline auto stream_value(const T& value, int)
    -> decltype(std::declval<std::ostringstream&>() << value, std::string()) {
    std::ostringstream output;
    output << value;
    return output.str();
}

template <typename T> inline std::string stream_value(const T&, long) {
    return "<value has no stream formatter>";
}

inline std::string describe_value(const std::string& value) {
    std::ostringstream output;
    output << "string(size=" << value.size() << ", value=\"";
    const std::size_t shown = value.size() < 128U ? value.size() : 128U;
    for (std::size_t index = 0U; index < shown; ++index) {
        const unsigned char byte = static_cast<unsigned char>(value[index]);
        switch (byte) {
        case '\\':
            output << "\\\\";
            break;
        case '"':
            output << "\\\"";
            break;
        case '\n':
            output << "\\n";
            break;
        case '\r':
            output << "\\r";
            break;
        case '\t':
            output << "\\t";
            break;
        default:
            if (byte < 0x20U || byte == 0x7fU) {
                static const char hex[] = "0123456789abcdef";
                output << "\\x" << hex[byte >> 4U] << hex[byte & 0x0fU];
            } else {
                output << static_cast<char>(byte);
            }
            break;
        }
    }
    output << '"';
    if (shown < value.size())
        output << "...(truncated)";
    return output.str();
}

inline std::string describe_value(const char* value) {
    return value == nullptr ? "<null>" : describe_value(std::string(value));
}

inline std::string describe_value(char* value) {
    return describe_value(static_cast<const char*>(value));
}

inline std::string describe_value(bool value) {
    return value ? "true" : "false";
}

inline std::string describe_value(char value) {
    std::ostringstream output;
    output << "'" << value << "' (" << static_cast<int>(value) << ')';
    return output.str();
}

inline std::string describe_value(signed char value) {
    return std::to_string(static_cast<int>(value));
}

inline std::string describe_value(unsigned char value) {
    return std::to_string(static_cast<unsigned int>(value));
}

inline std::string describe_value(std::future_status value) {
    switch (value) {
    case std::future_status::ready:
        return "ready";
    case std::future_status::timeout:
        return "timeout";
    case std::future_status::deferred:
        return "deferred";
    }
    return "unknown future status";
}

template <typename T>
inline typename std::enable_if<std::is_enum<T>::value, std::string>::type describe_value(T value) {
    typedef typename std::underlying_type<T>::type Underlying;
    return std::to_string(static_cast<long long>(static_cast<Underlying>(value)));
}

template <typename T>
inline typename std::enable_if<!std::is_enum<T>::value, std::string>::type describe_value(
    const T& value
) {
    return stream_value(value, 0);
}

template <typename T, typename Allocator>
inline std::string describe_value(const std::vector<T, Allocator>& values) {
    std::ostringstream output;
    output << "vector(size=" << values.size() << ", values=[";
    const std::size_t shown = values.size() < 8U ? values.size() : 8U;
    for (std::size_t index = 0U; index < shown; ++index) {
        if (index != 0U)
            output << ", ";
        output << describe_value(values[index]);
    }
    if (shown < values.size())
        output << ", ...";
    output << "])";
    return output.str();
}

template <typename Actual, typename Expected>
inline bool equal_values(const Actual& actual, const Expected& expected, std::true_type) {
    typedef typename std::common_type<Actual, Expected>::type Common;
    return static_cast<Common>(actual) == static_cast<Common>(expected);
}

template <typename Actual, typename Expected>
inline bool equal_values(const Actual& actual, const Expected& expected, std::false_type) {
    return actual == expected;
}

template <typename Actual, typename Expected>
inline bool equal_values(const Actual& actual, const Expected& expected) {
    typedef std::integral_constant<
        bool,
        std::is_arithmetic<Actual>::value && std::is_arithmetic<Expected>::value>
        ArithmeticComparison;
    return equal_values(actual, expected, ArithmeticComparison());
}

struct ErrorSnapshot {
    ErrorSnapshot()
        : errno_value(errno)
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
          ,
          win32_error(GetLastError()), socket_error(WSAGetLastError())
#endif
    {
    }

    int errno_value;
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    DWORD win32_error;
    int socket_error;
#endif
};

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
inline std::string win32_error_message(DWORD error) {
    if (error == ERROR_SUCCESS)
        return "success";
    char message[512];
    const DWORD size = FormatMessageA(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        error,
        0U,
        message,
        static_cast<DWORD>(sizeof(message)),
        nullptr
    );
    if (size == 0U)
        return "no system message available";
    std::string result(message, message + size);
    while (!result.empty() && (result.back() == '\r' || result.back() == '\n'))
        result.pop_back();
    return result;
}
#endif

} // namespace detail

inline std::string describe_value(const std::string& value) {
    return detail::describe_value(value);
}

inline std::string describe_value(const char* value) {
    return detail::describe_value(value);
}

inline std::string describe_value(bool value) {
    return detail::describe_value(value);
}

inline std::string describe_value(char value) {
    return detail::describe_value(value);
}

inline std::string describe_value(signed char value) {
    return detail::describe_value(value);
}

inline std::string describe_value(unsigned char value) {
    return detail::describe_value(value);
}

template <typename T> inline std::string describe_value(const T& value) {
    return detail::describe_value(value);
}

class DiagnosticContext {
public:
    template <typename T> DiagnosticContext& field(const char* name, const T& value) {
        fields_.push_back(std::make_pair(std::string(name), describe_value(value)));
        return *this;
    }

    const std::vector<std::pair<std::string, std::string>>& fields() const { return fields_; }

    void append(const DiagnosticContext& other) {
        fields_.insert(fields_.end(), other.fields_.begin(), other.fields_.end());
    }

    bool empty() const { return fields_.empty(); }

private:
    std::vector<std::pair<std::string, std::string>> fields_;
};

inline DiagnosticContext& pending_diagnostic_context() {
    static thread_local DiagnosticContext context;
    return context;
}

inline void record_diagnostic_context(const DiagnosticContext& context) {
    pending_diagnostic_context().append(context);
}

inline DiagnosticContext take_diagnostic_context() {
    DiagnosticContext context;
    context.append(pending_diagnostic_context());
    pending_diagnostic_context() = DiagnosticContext();
    return context;
}

inline const char* current_suite_name() {
    const char* name = active_context().suite_name.load();
    return name == nullptr ? "unscoped suite" : name;
}

inline const char* current_test_name() {
    const char* name = active_context().test_name.load();
    return name == nullptr ? current_suite_name() : name;
}

inline const char* current_phase() {
    const char* phase = active_context().phase.load();
    return phase == nullptr ? "<no phase set>" : phase;
}

inline void report_failure(
    const char* expression,
    const char* function,
    const char* file,
    int line,
    const std::string& message,
    const DiagnosticContext& context,
    const detail::ErrorSnapshot& errors
) {
    const std::uint64_t test_started_ms = active_context().started_ms.load();
    const std::uint64_t suite_started_ms = active_context().suite_started_ms.load();
    const std::uint64_t started_ms = test_started_ms != 0U ? test_started_ms : suite_started_ms;
    const std::uint64_t elapsed_ms = started_ms == 0U ? 0U : monotonic_ms() - started_ms;

    std::fprintf(stderr, "[ ASSERTION FAILED ]\n");
    std::fprintf(stderr, "  suite: %s\n", current_suite_name());
    std::fprintf(stderr, "  test: %s\n", current_test_name());
    std::fprintf(stderr, "  phase: %s\n", current_phase());
    std::fprintf(stderr, "  function: %s\n", function);
    std::fprintf(stderr, "  location: %s:%d\n", file, line);
    std::fprintf(stderr, "  condition: %s\n", expression);
    std::fprintf(stderr, "  condition_result: false\n");
    std::fprintf(stderr, "  elapsed_ms: %llu\n", static_cast<unsigned long long>(elapsed_ms));
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#ifdef REMOTE_EXEC_CPP_WINDOWS_NT31
    std::fprintf(stderr, "  build_profile: Windows NT 3.1\n");
#elif defined(REMOTE_EXEC_CPP_WINDOWS_NT3X)
    std::fprintf(stderr, "  build_profile: Windows NT 3.x\n");
#else
    std::fprintf(stderr, "  build_profile: Windows\n");
#endif
#ifdef REMOTE_EXEC_CPP_WINSOCK1
    std::fprintf(stderr, "  winsock: 1\n");
#else
    std::fprintf(stderr, "  winsock: 2\n");
#endif
#ifdef _WIN64
    std::fprintf(stderr, "  arch: x64\n");
#else
    std::fprintf(stderr, "  arch: x86\n");
#endif
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    std::fprintf(stderr, "  build_profile: POSIX\n");
    std::fprintf(stderr, "  arch_bits: %u\n", static_cast<unsigned>(sizeof(void*) * 8U));
#endif
#ifdef REMOTE_EXEC_CPP_HAS_TLS
    std::fprintf(stderr, "  tls: enabled\n");
#else
    std::fprintf(stderr, "  tls: disabled\n");
#endif
#ifdef REMOTE_EXEC_CPP_HAS_TEXT_ENCODING
    std::fprintf(stderr, "  text_encoding: enabled\n");
#else
    std::fprintf(stderr, "  text_encoding: disabled\n");
#endif
#ifdef REMOTE_EXEC_CPP_NO_FILE_LOCKS
    std::fprintf(stderr, "  file_locks: disabled\n");
#else
    std::fprintf(stderr, "  file_locks: enabled\n");
#endif
    std::fprintf(
        stderr,
        "  errno_snapshot: %d (%s)\n",
        errors.errno_value,
        errno_error::message_from_errno(errors.errno_value).c_str()
    );
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    std::fprintf(
        stderr,
        "  winsock_error_snapshot: %d (%s)\n",
        errors.socket_error,
        detail::win32_error_message(static_cast<DWORD>(errors.socket_error)).c_str()
    );
    std::fprintf(
        stderr,
        "  win32_error_snapshot: %lu (%s)\n",
        static_cast<unsigned long>(errors.win32_error),
        detail::win32_error_message(errors.win32_error).c_str()
    );
#endif
    if (!message.empty())
        std::fprintf(stderr, "  message: %s\n", message.c_str());
    for (const auto& field : context.fields())
        std::fprintf(stderr, "  %s: %s\n", field.first.c_str(), field.second.c_str());
    std::fflush(stderr);
    std::abort();
}

inline void fail(const char* expression, const char* function, const char* file, int line) {
    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    report_failure(expression, function, file, line, std::string(), context, errors);
}

inline void fail_message(
    const std::string& message,
    const char* function,
    const char* file,
    int line,
    const detail::ErrorSnapshot& errors
) {
    DiagnosticContext context = take_diagnostic_context();
    report_failure("TEST_FAIL_MESSAGE", function, file, line, message, context, errors);
}

inline void require(
    bool condition,
    const char* expression,
    const char* function,
    const char* file,
    int line
) {
    if (!condition) {
        fail(expression, function, file, line);
    } else {
        (void)take_diagnostic_context();
    }
}

inline void require_with(
    bool condition,
    const char* expression,
    const DiagnosticContext& context,
    const char* function,
    const char* file,
    int line,
    const detail::ErrorSnapshot& errors
) {
    if (!condition) {
        DiagnosticContext combined = take_diagnostic_context();
        combined.append(context);
        report_failure(expression, function, file, line, std::string(), combined, errors);
    } else {
        (void)take_diagnostic_context();
    }
}

template <typename Actual, typename Expected>
inline void require_equal(
    const Actual& actual,
    const Expected& expected,
    const char* actual_expression,
    const char* expected_expression,
    const char* function,
    const char* file,
    int line
) {
    if (detail::equal_values(actual, expected)) {
        (void)take_diagnostic_context();
        return;
    }
    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    context.field("actual_expression", actual_expression)
        .field("actual", actual)
        .field("expected_expression", expected_expression)
        .field("expected", expected);
    report_failure("actual == expected", function, file, line, std::string(), context, errors);
}

template <typename Actual, typename Expected>
inline void require_not_equal(
    const Actual& actual,
    const Expected& expected,
    const char* actual_expression,
    const char* expected_expression,
    const char* function,
    const char* file,
    int line
) {
    if (!detail::equal_values(actual, expected)) {
        (void)take_diagnostic_context();
        return;
    }
    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    context.field("actual_expression", actual_expression)
        .field("actual", actual)
        .field("unexpected_expression", expected_expression)
        .field("unexpected", expected);
    report_failure("actual != unexpected", function, file, line, std::string(), context, errors);
}

template <typename Actual, typename Expected>
inline void require_less_than(
    Actual actual,
    Expected expected,
    const char* actual_expression,
    const char* expected_expression,
    const char* function,
    const char* file,
    int line
) {
    if (actual < expected) {
        (void)take_diagnostic_context();
        return;
    }
    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    context.field("actual_expression", actual_expression)
        .field("actual", actual)
        .field("expected_expression", expected_expression)
        .field("expected_upper_bound", expected);
    report_failure("actual < expected", function, file, line, std::string(), context, errors);
}

template <typename Actual, typename Expected>
inline void require_less_or_equal(
    Actual actual,
    Expected expected,
    const char* actual_expression,
    const char* expected_expression,
    const char* function,
    const char* file,
    int line
) {
    if (actual <= expected) {
        (void)take_diagnostic_context();
        return;
    }
    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    context.field("actual_expression", actual_expression)
        .field("actual", actual)
        .field("expected_expression", expected_expression)
        .field("expected_upper_bound", expected);
    report_failure("actual <= expected", function, file, line, std::string(), context, errors);
}

template <typename Actual, typename Expected>
inline void require_greater_than(
    Actual actual,
    Expected expected,
    const char* actual_expression,
    const char* expected_expression,
    const char* function,
    const char* file,
    int line
) {
    if (actual > expected) {
        (void)take_diagnostic_context();
        return;
    }
    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    context.field("actual_expression", actual_expression)
        .field("actual", actual)
        .field("expected_expression", expected_expression)
        .field("expected_lower_bound", expected);
    report_failure("actual > expected", function, file, line, std::string(), context, errors);
}

template <typename Actual, typename Expected>
inline void require_greater_or_equal(
    Actual actual,
    Expected expected,
    const char* actual_expression,
    const char* expected_expression,
    const char* function,
    const char* file,
    int line
) {
    if (actual >= expected) {
        (void)take_diagnostic_context();
        return;
    }
    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    context.field("actual_expression", actual_expression)
        .field("actual", actual)
        .field("expected_expression", expected_expression)
        .field("expected_lower_bound", expected);
    report_failure("actual >= expected", function, file, line, std::string(), context, errors);
}

inline const char* future_status_name(std::future_status status) {
    switch (status) {
    case std::future_status::ready:
        return "ready";
    case std::future_status::timeout:
        return "timeout";
    case std::future_status::deferred:
        return "deferred";
    }
    return "unknown";
}

template <typename Future>
inline void require_future_status(
    Future& future,
    std::chrono::milliseconds requested_timeout,
    std::future_status expected_status,
    const char* future_expression,
    const char* function,
    const char* file,
    int line
) {
    const std::uint64_t started = monotonic_ms();
    const auto requested_timeout_ms = static_cast<unsigned long>(requested_timeout.count());
    const unsigned long effective_timeout_ms = timeout_ms(requested_timeout_ms);
    const std::future_status actual_status =
        future.wait_for(std::chrono::milliseconds(effective_timeout_ms));
    if (actual_status == expected_status) {
        (void)take_diagnostic_context();
        return;
    }

    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    context.field("future", future_expression)
        .field("expected_status", future_status_name(expected_status))
        .field("actual_status", future_status_name(actual_status))
        .field("requested_timeout_ms", requested_timeout_ms)
        .field("effective_timeout_ms", effective_timeout_ms)
        .field("elapsed_ms", monotonic_ms() - started);
    report_failure(
        "future.wait_for(timeout) == expected_status",
        function,
        file,
        line,
        std::string(),
        context,
        errors
    );
}

inline void require_socket_readable(
    SOCKET socket,
    unsigned long requested_timeout_ms,
    int expectation,
    const char* socket_expression,
    const char* function,
    const char* file,
    int line
) {
    const std::uint64_t started = monotonic_ms();
    const unsigned long effective_timeout_ms = timeout_ms(requested_timeout_ms);
    const int result = wait_socket_readable(socket, effective_timeout_ms);
    const bool passed = expectation == 1   ? result > 0
                        : expectation == 0 ? result == 0
                                           : result != 0;
    if (passed) {
        (void)take_diagnostic_context();
        return;
    }

    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    context.field("socket", socket_expression)
        .field("socket_value", socket)
        .field(
            "expected",
            expectation == 1   ? "readable"
            : expectation == 0 ? "not readable"
                               : "nonzero result"
        )
        .field("wait_result", result)
        .field("requested_timeout_ms", requested_timeout_ms)
        .field("effective_timeout_ms", effective_timeout_ms)
        .field("elapsed_ms", monotonic_ms() - started);
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    if (result < 0) {
        context.field("socket_operation", "select/readiness wait failed")
            .field("socket_error", errors.socket_error)
            .field(
                "socket_error_message",
                detail::win32_error_message(static_cast<DWORD>(errors.socket_error))
            );
    }
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    if (result < 0) {
        context.field("socket_operation", "select/readiness wait failed")
            .field("errno", errors.errno_value)
            .field("errno_message", errno_error::message_from_errno(errors.errno_value));
    }
#endif
    report_failure(
        expectation == 1   ? "wait_socket_readable(socket, timeout) > 0"
        : expectation == 0 ? "wait_socket_readable(socket, timeout) == 0"
                           : "wait_socket_readable(socket, timeout) != 0",
        function,
        file,
        line,
        std::string(),
        context,
        errors
    );
}

inline void require_atomic_true(
    const std::atomic<bool>& value,
    unsigned long requested_timeout_ms,
    const char* value_expression,
    const char* function,
    const char* file,
    int line
) {
    const std::uint64_t started = monotonic_ms();
    const unsigned long effective_timeout_ms = timeout_ms(requested_timeout_ms);
    const std::uint64_t deadline = started + effective_timeout_ms;
    while (!value.load() && monotonic_ms() < deadline)
        platform::sleep_ms(10UL);
    if (value.load()) {
        (void)take_diagnostic_context();
        return;
    }

    const detail::ErrorSnapshot errors;
    DiagnosticContext context = take_diagnostic_context();
    context.field("condition", value_expression)
        .field("final_value", value.load())
        .field("requested_timeout_ms", requested_timeout_ms)
        .field("effective_timeout_ms", effective_timeout_ms)
        .field("elapsed_ms", monotonic_ms() - started);
    report_failure(
        "atomic condition became true before deadline",
        function,
        file,
        line,
        std::string(),
        context,
        errors
    );
}

inline bool wait_until_true(const std::atomic<bool>& value, unsigned long timeout_ms) {
    const std::uint64_t started = monotonic_ms();
    const unsigned long effective_timeout = test_assert::timeout_ms(timeout_ms);
    const std::uint64_t deadline = started + effective_timeout;
    while (monotonic_ms() < deadline) {
        if (value.load()) {
            (void)take_diagnostic_context();
            return true;
        }
        platform::sleep_ms(10UL);
    }
    if (value.load()) {
        (void)take_diagnostic_context();
        return true;
    }
    DiagnosticContext context = take_diagnostic_context();
    context.field("condition", "atomic flag became true")
        .field("final_value", value.load())
        .field("requested_timeout_ms", timeout_ms)
        .field("effective_timeout_ms", effective_timeout)
        .field("elapsed_ms", monotonic_ms() - started);
    record_diagnostic_context(context);
    return false;
}

template <typename Rep, typename Period>
inline std::chrono::milliseconds milliseconds(std::chrono::duration<Rep, Period> duration) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration);
}

} // namespace test_assert

#define TEST_ASSERT(...)                                                                           \
    do {                                                                                           \
        ::test_assert::require(                                                                    \
            static_cast<bool>((__VA_ARGS__)),                                                      \
            #__VA_ARGS__,                                                                          \
            __func__,                                                                              \
            __FILE__,                                                                              \
            __LINE__                                                                               \
        );                                                                                         \
    } while (0)

#define TEST_ASSERT_WITH(context, ...)                                                             \
    do {                                                                                           \
        const bool test_assert_result = static_cast<bool>((__VA_ARGS__));                          \
        if (!test_assert_result) {                                                                 \
            const ::test_assert::detail::ErrorSnapshot test_assert_errors;                         \
            const ::test_assert::DiagnosticContext test_assert_context = (context);                \
            ::test_assert::require_with(                                                           \
                test_assert_result,                                                                \
                #__VA_ARGS__,                                                                      \
                test_assert_context,                                                               \
                __func__,                                                                          \
                __FILE__,                                                                          \
                __LINE__,                                                                          \
                test_assert_errors                                                                 \
            );                                                                                     \
        } else                                                                                     \
            (void)::test_assert::take_diagnostic_context();                                        \
    } while (0)

#define TEST_ASSERT_EQ(actual, expected)                                                           \
    do {                                                                                           \
        ::test_assert::require_equal(                                                              \
            (actual),                                                                              \
            (expected),                                                                            \
            #actual,                                                                               \
            #expected,                                                                             \
            __func__,                                                                              \
            __FILE__,                                                                              \
            __LINE__                                                                               \
        );                                                                                         \
    } while (0)

#define TEST_ASSERT_NE(actual, unexpected)                                                         \
    do {                                                                                           \
        ::test_assert::require_not_equal(                                                          \
            (actual),                                                                              \
            (unexpected),                                                                          \
            #actual,                                                                               \
            #unexpected,                                                                           \
            __func__,                                                                              \
            __FILE__,                                                                              \
            __LINE__                                                                               \
        );                                                                                         \
    } while (0)

#define TEST_ASSERT_LT(actual, expected)                                                           \
    do {                                                                                           \
        ::test_assert::require_less_than(                                                          \
            (actual),                                                                              \
            (expected),                                                                            \
            #actual,                                                                               \
            #expected,                                                                             \
            __func__,                                                                              \
            __FILE__,                                                                              \
            __LINE__                                                                               \
        );                                                                                         \
    } while (0)

#define TEST_ASSERT_LE(actual, expected)                                                           \
    do {                                                                                           \
        ::test_assert::require_less_or_equal(                                                      \
            (actual),                                                                              \
            (expected),                                                                            \
            #actual,                                                                               \
            #expected,                                                                             \
            __func__,                                                                              \
            __FILE__,                                                                              \
            __LINE__                                                                               \
        );                                                                                         \
    } while (0)

#define TEST_ASSERT_GT(actual, expected)                                                           \
    do {                                                                                           \
        ::test_assert::require_greater_than(                                                       \
            (actual),                                                                              \
            (expected),                                                                            \
            #actual,                                                                               \
            #expected,                                                                             \
            __func__,                                                                              \
            __FILE__,                                                                              \
            __LINE__                                                                               \
        );                                                                                         \
    } while (0)

#define TEST_ASSERT_GE(actual, expected)                                                           \
    do {                                                                                           \
        ::test_assert::require_greater_or_equal(                                                   \
            (actual),                                                                              \
            (expected),                                                                            \
            #actual,                                                                               \
            #expected,                                                                             \
            __func__,                                                                              \
            __FILE__,                                                                              \
            __LINE__                                                                               \
        );                                                                                         \
    } while (0)

#define TEST_ASSERT_FUTURE_STATUS(future, timeout_ms, expected_status)                             \
    do {                                                                                           \
        auto& test_assert_future = (future);                                                       \
        ::test_assert::require_future_status(                                                      \
            test_assert_future,                                                                    \
            ::test_assert::milliseconds((timeout_ms)),                                             \
            (expected_status),                                                                     \
            #future,                                                                               \
            __func__,                                                                              \
            __FILE__,                                                                              \
            __LINE__                                                                               \
        );                                                                                         \
    } while (0)

#define TEST_ASSERT_FUTURE_READY(future, timeout_ms)                                               \
    TEST_ASSERT_FUTURE_STATUS(future, timeout_ms, std::future_status::ready)

#define TEST_ASSERT_FUTURE_TIMEOUT(future, timeout_ms)                                             \
    TEST_ASSERT_FUTURE_STATUS(future, timeout_ms, std::future_status::timeout)

#define TEST_ASSERT_SOCKET_READABLE(socket, timeout_ms)                                            \
    ::test_assert::require_socket_readable(                                                        \
        (socket),                                                                                  \
        (timeout_ms),                                                                              \
        1,                                                                                         \
        #socket,                                                                                   \
        __func__,                                                                                  \
        __FILE__,                                                                                  \
        __LINE__                                                                                   \
    )

#define TEST_ASSERT_SOCKET_QUIET(socket, timeout_ms)                                               \
    ::test_assert::require_socket_readable(                                                        \
        (socket),                                                                                  \
        (timeout_ms),                                                                              \
        0,                                                                                         \
        #socket,                                                                                   \
        __func__,                                                                                  \
        __FILE__,                                                                                  \
        __LINE__                                                                                   \
    )

#define TEST_ASSERT_SOCKET_NONZERO(socket, timeout_ms)                                             \
    ::test_assert::require_socket_readable(                                                        \
        (socket),                                                                                  \
        (timeout_ms),                                                                              \
        2,                                                                                         \
        #socket,                                                                                   \
        __func__,                                                                                  \
        __FILE__,                                                                                  \
        __LINE__                                                                                   \
    )

#define TEST_ASSERT_ATOMIC_TRUE(value, timeout_ms)                                                 \
    ::test_assert::require_atomic_true((value), (timeout_ms), #value, __func__, __FILE__, __LINE__)

#define TEST_RECORD_CONTEXT(context) ::test_assert::record_diagnostic_context((context))

#define TEST_FAIL_MESSAGE(...)                                                                     \
    do {                                                                                           \
        const ::test_assert::detail::ErrorSnapshot test_assert_errors;                             \
        const std::string test_assert_message((__VA_ARGS__));                                      \
        ::test_assert::fail_message(                                                               \
            test_assert_message,                                                                   \
            __func__,                                                                              \
            __FILE__,                                                                              \
            __LINE__,                                                                              \
            test_assert_errors                                                                     \
        );                                                                                         \
    } while (0)

#define TEST_RUN(...)                                                                              \
    do {                                                                                           \
        const char* test_name = #__VA_ARGS__;                                                      \
        ::test_assert::TestScope test_scope(test_name);                                            \
        __VA_ARGS__;                                                                               \
    } while (0)

#define TEST_PHASE(name) ::test_assert::PhaseScope test_assert_phase_scope_##__LINE__(name)

#define TEST_SUITE(name) ::test_assert::SuiteScope test_assert_suite_scope(name)
