#include <cctype>
#include <string>
#include <vector>

#ifdef _WIN32
#include "platform/win32_dynamic.h"
#include "platform/win32_native_string.h"
#include <windows.h>
#endif

#include "core/logging.h"
#include "platform/path_utils.h"
#include "policy/path_compare.h"
#include "policy/path_policy.h"

namespace {

struct ParsedPath {
    std::string prefix;
    std::vector<std::string> components;
};

bool is_separator(PathStyle style, char ch) {
    if (style == PATH_STYLE_WINDOWS) {
        return ch == '\\' || ch == '/';
    }
    return ch == '/';
}

ParsedPath parse_host_path(const std::string& raw) {
    const PathPolicy policy = host_path_policy();
    const std::string normalized = normalize_for_system(policy, raw);
    ParsedPath parsed;
    std::size_t start = 0;

    path_utils::AbsolutePathPrefix parsed_prefix;
    if (path_utils::parse_absolute_path_prefix(policy.style, normalized, &parsed_prefix)) {
        parsed.prefix = parsed_prefix.value;
        start = parsed_prefix.start;
    }

    std::string current;
    for (std::size_t i = start; i < normalized.size(); ++i) {
        const char ch = normalized[i];
        if (is_separator(policy.style, ch)) {
            if (!current.empty()) {
                parsed.components.push_back(current);
                current.clear();
            }
            continue;
        }
        current.push_back(ch);
    }

    if (!current.empty()) {
        parsed.components.push_back(current);
    }

    return parsed;
}

#ifdef _WIN32
#ifndef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
typedef int(WINAPI* CompareStringOrdinalFn)(const WCHAR*, int, const WCHAR*, int, BOOL);

std::wstring wide_from_utf8(const std::string& value) {
    try {
        return win32_utf8::wide_from_utf8(value);
    } catch (const std::exception&) {
        throw std::runtime_error("unable to decode UTF-8 path");
    }
}

CompareStringOrdinalFn compare_string_ordinal_fn() {
    static const CompareStringOrdinalFn fn = []() -> CompareStringOrdinalFn {
        HMODULE kernel32 = GetModuleHandleA("kernel32.dll");
        if (kernel32 == nullptr) {
            return nullptr;
        }
        return remote_exec_win32::proc_address_as<CompareStringOrdinalFn>(
            GetProcAddress(kernel32, "CompareStringOrdinal")
        );
    }();
    return fn;
}
#endif

bool ascii_only(const std::string& value) {
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (static_cast<unsigned char>(value[i]) >= 0x80U) {
            return false;
        }
    }
    return true;
}

bool ascii_case_equal(const std::string& left, const std::string& right) {
    if (left.size() != right.size()) {
        return false;
    }

    for (std::size_t i = 0; i < left.size(); ++i) {
        const unsigned char left_ch = static_cast<unsigned char>(left[i]);
        const unsigned char right_ch = static_cast<unsigned char>(right[i]);
        if (std::tolower(left_ch) != std::tolower(right_ch)) {
            return false;
        }
    }

    return true;
}

bool component_equal(const std::string& left, const std::string& right) {
    if (ascii_only(left) && ascii_only(right)) {
        return ascii_case_equal(left, right);
    }
    try {
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
        const remote_exec_win32::NativeString left_native =
            remote_exec_win32::native_from_utf8(left, "CompareStringA");
        const remote_exec_win32::NativeString right_native =
            remote_exec_win32::native_from_utf8(right, "CompareStringA");
        return CompareStringA(
                   LOCALE_USER_DEFAULT,
                   NORM_IGNORECASE,
                   left_native.empty() ? nullptr : left_native.data(),
                   static_cast<int>(left_native.size()),
                   right_native.empty() ? nullptr : right_native.data(),
                   static_cast<int>(right_native.size())
               )
               == CSTR_EQUAL;
#else
        const std::wstring left_wide = wide_from_utf8(left);
        const std::wstring right_wide = wide_from_utf8(right);
        const CompareStringOrdinalFn ordinal = compare_string_ordinal_fn();
        if (ordinal != nullptr) {
            return ordinal(
                       left_wide.empty() ? nullptr : left_wide.data(),
                       static_cast<int>(left_wide.size()),
                       right_wide.empty() ? nullptr : right_wide.data(),
                       static_cast<int>(right_wide.size()),
                       TRUE
                   )
                   == CSTR_EQUAL;
        }
        return CompareStringW(
                   LOCALE_USER_DEFAULT,
                   NORM_IGNORECASE,
                   left_wide.empty() ? nullptr : left_wide.data(),
                   static_cast<int>(left_wide.size()),
                   right_wide.empty() ? nullptr : right_wide.data(),
                   static_cast<int>(right_wide.size())
               )
               == CSTR_EQUAL;
#endif
    } catch (const std::exception& ex) {
        LogMessageBuilder message("Windows path comparison fallback to ASCII case folding");
        message.quoted_field("left", preview_text(left, LOG_PREVIEW_LIMIT))
            .quoted_field("right", preview_text(right, LOG_PREVIEW_LIMIT))
            .raw(std::string("error=") + ex.what());
        log_message(LOG_WARN, "path_policy", message.str());
        return ascii_case_equal(left, right);
    }
}
#else
bool component_equal(const std::string& left, const std::string& right) {
    return left == right;
}
#endif

bool prefixes_equal(const ParsedPath& left, const ParsedPath& right) {
    return component_equal(left.prefix, right.prefix);
}

} // namespace

bool host_path_equal(const std::string& left, const std::string& right) {
    const ParsedPath left_path = parse_host_path(left);
    const ParsedPath right_path = parse_host_path(right);
    if (!prefixes_equal(left_path, right_path)) {
        return false;
    }
    if (left_path.components.size() != right_path.components.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left_path.components.size(); ++i) {
        if (!component_equal(left_path.components[i], right_path.components[i])) {
            return false;
        }
    }
    return true;
}

bool host_path_has_prefix(const std::string& path, const std::string& prefix) {
    const ParsedPath path_value = parse_host_path(path);
    const ParsedPath prefix_value = parse_host_path(prefix);
    if (!prefixes_equal(path_value, prefix_value)) {
        return false;
    }
    if (path_value.components.size() < prefix_value.components.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix_value.components.size(); ++i) {
        if (!component_equal(path_value.components[i], prefix_value.components[i])) {
            return false;
        }
    }
    return true;
}

bool host_path_is_within(const std::string& path, const std::string& root) {
#ifndef _WIN32
    if (root == "/") {
        return !path.empty() && path[0] == '/';
    }
    if (path == root) {
        return true;
    }
    if (path.size() <= root.size() || path.compare(0, root.size(), root) != 0) {
        return false;
    }
    return root[root.size() - 1] == '/' || path[root.size()] == '/';
#else
    return host_path_has_prefix(path, root);
#endif
}
