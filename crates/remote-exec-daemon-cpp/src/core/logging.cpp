#include "platform/platform_macro.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <sstream>
#include <string>
#include <vector>

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include <windows.h>
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
#include <sys/time.h>
#endif

#include "core/logging.h"
#include "core/text_utils.h"

// Component filter keys recognized in REMOTE_EXEC_LOG / RUST_LOG filter strings.
// The "_xp" variants are legacy aliases kept for backward compatibility with
// configs that used the XP-targeted binary name.
static const char* const kFilterKeyFull = "remote_exec_daemon_cpp";
static const char* const kFilterKeyShort = "daemon_cpp";
static const char* const kFilterKeyRustDaemon = "remote_exec_daemon";
static const char* const kFilterKeyXpFull = "remote_exec_daemon_xp";
static const char* const kFilterKeyXpShort = "daemon_xp";

static bool parse_level_token(const std::string& raw, LogLevel* level) {
    const std::string token = lowercase_ascii(trim_ascii(raw));
    if (token == "trace") {
        *level = LOG_TRACE;
        return true;
    }
    if (token == "debug") {
        *level = LOG_DEBUG;
        return true;
    }
    if (token == "info") {
        *level = LOG_INFO;
        return true;
    }
    if (token == "warn" || token == "warning") {
        *level = LOG_WARN;
        return true;
    }
    if (token == "error") {
        *level = LOG_ERROR;
        return true;
    }
    if (token == "off") {
        *level = LOG_OFF;
        return true;
    }
    return false;
}

static std::vector<std::string> split_filters(const std::string& raw) {
    std::vector<std::string> parts;
    std::string current;
    for (std::size_t index = 0; index < raw.size(); ++index) {
        const char ch = raw[index];
        if (ch == ',') {
            parts.push_back(current);
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    parts.push_back(current);
    return parts;
}

static bool valid_target_token(const std::string& target) {
    if (target.empty())
        return false;
    bool has_segment_character = false;
    for (std::size_t index = 0; index < target.size(); ++index) {
        const unsigned char ch = static_cast<unsigned char>(target[index]);
        if (std::isalnum(ch) || ch == '_') {
            has_segment_character = true;
            continue;
        }
        if (ch != ':' || !has_segment_character || index + 1U >= target.size()
            || target[index + 1U] != ':') {
            return false;
        }
        has_segment_character = false;
        ++index;
    }
    return has_segment_character;
}

static bool cpp_daemon_target(const std::string& target) {
    return target == kFilterKeyFull || target == kFilterKeyShort || target == kFilterKeyRustDaemon
           || target == kFilterKeyXpFull || target == kFilterKeyXpShort;
}

static bool parse_filter_value(const char* raw, LogLevel* result) {
    if (raw == nullptr)
        return false;
    if (raw[0] == '\0') {
        *result = LOG_OFF;
        return true;
    }

    LogLevel default_level = LOG_INFO;
    bool has_default_level = false;
    bool has_component_level = false;
    LogLevel component_level = LOG_INFO;
    const std::vector<std::string> parts = split_filters(raw);

    for (std::size_t index = 0; index < parts.size(); ++index) {
        if (parts[index].empty())
            continue;
        const std::string token = trim_ascii(parts[index]);
        if (token.empty())
            return false;
        const std::size_t equals = token.find('=');
        if (equals == std::string::npos) {
            LogLevel parsed = LOG_INFO;
            if (parse_level_token(token, &parsed)) {
                default_level = parsed;
                has_default_level = true;
            } else {
                const std::string target = lowercase_ascii(token);
                if (!valid_target_token(target))
                    return false;
                if (cpp_daemon_target(target)) {
                    component_level = LOG_TRACE;
                    has_component_level = true;
                }
            }
            continue;
        }

        const std::string key = lowercase_ascii(trim_ascii(token.substr(0, equals)));
        const std::string value = trim_ascii(token.substr(equals + 1));
        LogLevel parsed = LOG_INFO;
        if (token.find('=', equals + 1) != std::string::npos || !valid_target_token(key)
            || !parse_level_token(value, &parsed))
            return false;
        if (cpp_daemon_target(key)) {
            component_level = parsed;
            has_component_level = true;
        }
    }

    *result = has_component_level ? component_level : has_default_level ? default_level : LOG_OFF;
    return true;
}

static LogLevel configured_level() {
    static bool initialized = false;
    static LogLevel level = LOG_INFO;

    if (!initialized) {
        const char* raw = std::getenv("REMOTE_EXEC_LOG");
        LogLevel parsed = LOG_INFO;
        bool parsed_filter = parse_filter_value(raw, &parsed);
        if (!parsed_filter)
            parsed_filter = parse_filter_value(std::getenv("RUST_LOG"), &parsed);
        if (parsed_filter)
            level = parsed;
        initialized = true;
    }

    return level;
}

static const char* level_name(LogLevel level) {
    switch (level) {
    case LOG_TRACE:
        return "TRACE";
    case LOG_DEBUG:
        return "DEBUG";
    case LOG_INFO:
        return "INFO";
    case LOG_WARN:
        return "WARN";
    case LOG_ERROR:
        return "ERROR";
    case LOG_OFF:
        return "OFF";
    }
    return "INFO";
}

void init_logging() {
    (void)configured_level();
}

bool log_enabled(LogLevel level) {
    const LogLevel configured = configured_level();
    if (configured == LOG_OFF) {
        return false;
    }
    return static_cast<int>(level) >= static_cast<int>(configured);
}

static void write_log_message(
    LogLevel level,
    const std::string& component,
    const std::string& message
) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    SYSTEMTIME now;
    GetLocalTime(&now);
    const int year = static_cast<int>(now.wYear);
    const int month = static_cast<int>(now.wMonth);
    const int day = static_cast<int>(now.wDay);
    const int hour = static_cast<int>(now.wHour);
    const int minute = static_cast<int>(now.wMinute);
    const int second = static_cast<int>(now.wSecond);
    const int millisecond = static_cast<int>(now.wMilliseconds);
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    struct tm local_time;
    localtime_r(&tv.tv_sec, &local_time);
    const int year = local_time.tm_year + 1900;
    const int month = local_time.tm_mon + 1;
    const int day = local_time.tm_mday;
    const int hour = local_time.tm_hour;
    const int minute = local_time.tm_min;
    const int second = local_time.tm_sec;
    const int millisecond = static_cast<int>(tv.tv_usec / 1000);
#endif

    std::fprintf(
        stderr,
        "%04d-%02d-%02d %02d:%02d:%02d.%03d %-5s %s %s\n",
        year,
        month,
        day,
        hour,
        minute,
        second,
        millisecond,
        level_name(level),
        component.c_str(),
        message.c_str()
    );
    std::fflush(stderr);
}

void log_message(LogLevel level, const std::string& component, const std::string& message) {
    if (log_enabled(level)) {
        write_log_message(level, component, message);
    }
}

void log_fatal_error(const std::string& component, const std::string& message) {
    write_log_message(LOG_ERROR, component, message);
}

std::string preview_text(const std::string& text, std::size_t limit) {
    if (text.size() <= limit) {
        return text;
    }
    return text.substr(0, limit) + "...";
}

LogMessageBuilder::LogMessageBuilder(const std::string& prefix) : needs_separator_(false) {
    if (!prefix.empty()) {
        out_ << prefix;
        needs_separator_ = true;
    }
}

LogMessageBuilder& LogMessageBuilder::raw(const std::string& token) {
    append_separator();
    out_ << token;
    return *this;
}

LogMessageBuilder& LogMessageBuilder::quoted_field(
    const std::string& name,
    const std::string& value
) {
    append_separator();
    out_ << name << "=`" << value << "`";
    return *this;
}

LogMessageBuilder& LogMessageBuilder::bool_field(const std::string& name, bool value) {
    append_separator();
    out_ << name << "=" << (value ? "true" : "false");
    return *this;
}

std::string LogMessageBuilder::str() const {
    return out_.str();
}

void LogMessageBuilder::append_separator() {
    if (needs_separator_) {
        out_ << ' ';
    } else {
        needs_separator_ = true;
    }
}
