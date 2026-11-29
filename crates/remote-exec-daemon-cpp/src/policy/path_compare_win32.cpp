#include <atomic>
#include <cctype>
#include <exception>
#include <stdexcept>
#include <string>
#include <windows.h>

#include "core/exception_message.h"
#include "core/logging.h"
#include "platform/win32_dynamic.h"
#include "platform/win32_native_string.h"

namespace {

#ifndef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
typedef int(WINAPI* CompareStringOrdinalFn)(const WCHAR*, int, const WCHAR*, int, BOOL);

std::wstring wide_from_utf8(const std::string& value) {
    try {
        return win32_utf8::wide_from_utf8(value);
    } catch (const std::exception&) {
        std::throw_with_nested(std::runtime_error("unable to decode UTF-8 path"));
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

} // namespace

bool windows_path_component_equal(const std::string& left, const std::string& right) {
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
    } catch (const std::exception&) {
        static std::atomic<bool> warned(false);
        if (warned.exchange(true))
            return ascii_case_equal(left, right);
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "path_policy",
            LogMessageBuilder("Windows path comparison fallback to ASCII case folding")
                .quoted_field("left", preview_text(left, LOG_PREVIEW_LIMIT))
                .quoted_field("right", preview_text(right, LOG_PREVIEW_LIMIT))
                .raw(std::string("error=") + exception_message(std::current_exception()))
                .str()
        );
        return ascii_case_equal(left, right);
    }
}
