#include "core/exception_message.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include <windows.h>

#include "core/logging.h"
#include "exec/console_output.h"
#include "exec/utf8_stream_decode.h"
#include "platform/platform.h"
#include "platform/win32_dynamic.h"
#include "platform/win32_error.h"
#include "platform/win32_utf8.h"
#include "win32_pipe_io.h"

namespace {

void log_console_decode_fallback_once(
    const char* fallback,
    const std::exception_ptr& failure,
    bool ansi_fallback
) {
    static std::atomic<bool> logged_oem_to_ansi(false);
    static std::atomic<bool> logged_ansi_to_replacement(false);
    std::atomic<bool>* flag = ansi_fallback ? &logged_oem_to_ansi : &logged_ansi_to_replacement;
    if (flag->exchange(true)) {
        return;
    }
    REMOTE_EXEC_CPP_LOG(
        LOG_WARN,
        "console_output",
        std::string("console output decode failed; falling back to ") + fallback + ": "
            + exception_message(failure)
    );
}

typedef UINT(WINAPI* GetConsoleOutputCodePageFn)();

UINT active_console_output_code_page() {
    HMODULE kernel32 = GetModuleHandleA("kernel32.dll");
    if (kernel32 == nullptr) {
        return 0U;
    }
    FARPROC proc = GetProcAddress(kernel32, "GetConsoleOutputCP");
    if (proc == nullptr) {
        return 0U;
    }
    GetConsoleOutputCodePageFn get_console_output_code_page =
        remote_exec_win32::proc_address_as<GetConsoleOutputCodePageFn>(proc);
    return get_console_output_code_page();
}

UINT primary_console_output_code_page() {
    const UINT console_output_code_page = active_console_output_code_page();
    return console_output_code_page == 0U ? GetOEMCP() : console_output_code_page;
}

std::string utf8_from_wide(const std::wstring& wide) {
    return win32_utf8::utf8_from_wide(wide);
}

int code_page_wide_length(UINT code_page, const char* raw, int size, DWORD* flags) {
    *flags = MB_ERR_INVALID_CHARS;
    int length = MultiByteToWideChar(code_page, *flags, raw, size, nullptr, 0);
    if (length <= 0) {
        const DWORD error = GetLastError();
        // NT 3.1 reports INVALID_PARAMETER for the unsupported strict flag;
        // newer systems use INVALID_FLAGS. A retry with no flags still rejects
        // unavailable code pages and other invalid conversion parameters.
        if (error == ERROR_INVALID_FLAGS || error == ERROR_INVALID_PARAMETER) {
            *flags = 0U;
            length = MultiByteToWideChar(code_page, *flags, raw, size, nullptr, 0);
        }
    }
    return length;
}

bool uses_dbcs_byte_boundaries(UINT code_page) {
    // These Windows code pages have stateless single-/double-byte characters.
    // Do not infer this from CPINFO::MaxCharSize: UTF-8, GB18030 and ISO-2022
    // encodings need different boundary/state handling.
    switch (code_page) {
    case 932U:  // Shift-JIS
    case 936U:  // GBK
    case 949U:  // Korean
    case 950U:  // Big5
    case 1361U: // Johab
        return true;
    default:
        return false;
    }
}

bool is_code_page_lead_byte(const CPINFO& info, unsigned char byte) {
    for (std::size_t index = 0U; index + 1U < sizeof(info.LeadByte); index += 2U) {
        const unsigned char first = info.LeadByte[index];
        const unsigned char last = info.LeadByte[index + 1U];
        if (first == 0U && last == 0U) {
            break;
        }
        if (byte >= first && byte <= last) {
            return true;
        }
    }
    return false;
}

std::size_t complete_dbcs_prefix(const CPINFO& info, const char* raw, std::size_t size) {
    std::size_t offset = 0U;
    while (offset < size) {
        if (!is_code_page_lead_byte(info, static_cast<unsigned char>(raw[offset]))) {
            ++offset;
            continue;
        }
        // A complete pair may have a trail byte that is also in the lead
        // ranges. Consume it as this pair's trail rather than treating it as
        // the start of another character.
        if (size - offset < 2U) {
            return offset;
        }
        offset += 2U;
    }
    return size;
}

void carry_incomplete_dbcs_suffix(
    UINT code_page,
    const CPINFO& info,
    std::string* raw,
    std::string* carry
) {
    if (!uses_dbcs_byte_boundaries(code_page) || raw->empty()) {
        return;
    }
    const std::size_t prefix = complete_dbcs_prefix(info, raw->data(), raw->size());
    if (prefix < raw->size()) {
        carry->assign(*raw, prefix, raw->size() - prefix);
        raw->resize(prefix);
    }
}

std::string utf8_from_code_page(UINT code_page, const std::string& raw) {
    if (raw.empty()) {
        return "";
    }

    DWORD flags = 0U;
    const int wide_length =
        code_page_wide_length(code_page, raw.data(), static_cast<int>(raw.size()), &flags);
    if (wide_length <= 0) {
        throw std::runtime_error(last_error_message("MultiByteToWideChar"));
    }

    std::wstring wide;
    wide.resize(static_cast<std::size_t>(wide_length));
    if (MultiByteToWideChar(
            code_page,
            flags,
            raw.data(),
            static_cast<int>(raw.size()),
            &wide[0],
            wide_length
        )
        <= 0) {
        throw std::runtime_error(last_error_message("MultiByteToWideChar"));
    }
    return utf8_from_wide(wide);
}

bool code_page_decodes(UINT code_page, const char* raw, std::size_t raw_size) {
    if (raw_size == 0U) {
        return true;
    }
    if (raw_size > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return false;
    }

    DWORD flags = 0U;
    return code_page_wide_length(code_page, raw, static_cast<int>(raw_size), &flags) > 0;
}

unsigned int max_code_page_char_size(UINT code_page) {
    CPINFO info = {};
    if (GetCPInfo(code_page, &info) == 0 || info.MaxCharSize <= 1U) {
        return 1U;
    }
    return info.MaxCharSize;
}

void carry_incomplete_code_page_suffix(UINT code_page, std::string* raw, std::string* carry) {
    if (raw->empty()) {
        return;
    }

    if (uses_dbcs_byte_boundaries(code_page)) {
        // ASCII-only batches cannot end in a DBCS lead; avoid metadata lookup
        // and a full-buffer scan on the common command-output path.
        if (static_cast<unsigned char>(raw->back()) < 0x80U) {
            return;
        }
        CPINFO info = {};
        if (GetCPInfo(code_page, &info) == 0) {
            return;
        }
        carry_incomplete_dbcs_suffix(code_page, info, raw, carry);
        return;
    }

    // Preserve the prior native boundary handling for other legacy pages,
    // including GB18030 and stateful pages. The targeted workaround above
    // applies only to the common stateless DBCS code pages.
    const unsigned int max_char_size = max_code_page_char_size(code_page);
    if (max_char_size <= 1U || code_page_decodes(code_page, raw->data(), raw->size())) {
        return;
    }
    const std::size_t max_suffix =
        std::min<std::size_t>(raw->size(), static_cast<std::size_t>(max_char_size - 1U));
    for (std::size_t suffix_size = 1U; suffix_size <= max_suffix; ++suffix_size) {
        const std::size_t prefix_size = raw->size() - suffix_size;
        if (prefix_size == 0U || code_page_decodes(code_page, raw->data(), prefix_size)) {
            carry->assign(*raw, prefix_size, suffix_size);
            raw->erase(prefix_size);
            return;
        }
    }
}

// Console/pipe output: decode with the active code page and the ANSI fallback.
// If both fail, the intended last resort is the internal UTF-8 stream decoder.
// Explicit UTF-8 streams (winpty/terminal) call utf8_stream_decode directly.
std::string decode_console_output_with_code_pages(
    UINT primary_code_page,
    UINT fallback_code_page,
    std::string* carry,
    const std::string& raw_chunk,
    bool flush
) {
    if (primary_code_page == CP_UTF8) {
        return utf8_stream_decode::decode_utf8_stream_chunk(carry, raw_chunk, flush);
    }

    std::string raw = *carry;
    raw += raw_chunk;
    carry->clear();

    if (raw.empty()) {
        return "";
    }

    if (!flush) {
        carry_incomplete_code_page_suffix(primary_code_page, &raw, carry);
        if (raw.empty()) {
            return "";
        }
    }

    try {
        return utf8_from_code_page(primary_code_page, raw);
    } catch (const std::exception&) {
        log_console_decode_fallback_once("ANSI code page", std::current_exception(), true);
        try {
            return utf8_from_code_page(fallback_code_page, raw);
        } catch (const std::exception&) {
            log_console_decode_fallback_once(
                "UTF-8 replacement decoding",
                std::current_exception(),
                false
            );
            raw += *carry;
            carry->clear();
            return utf8_stream_decode::decode_utf8_stream_chunk(carry, raw, flush);
        }
    }
}

std::string read_blocking_raw(HANDLE pipe, bool* eof) {
    char buffer[4096];
    DWORD read = 0;
    if (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) == 0) {
        const DWORD error = GetLastError();
        if (is_win32_pipe_closed_error(error)) {
            *eof = true;
            return "";
        }
        throw std::runtime_error(last_error_message("ReadFile"));
    }
    if (read == 0) {
        *eof = true;
        return "";
    }
    return std::string(buffer, static_cast<std::size_t>(read));
}

} // namespace

std::string read_available_console_output(HANDLE pipe, std::string* carry) {
    return decode_console_output_with_code_pages(
        primary_console_output_code_page(),
        CP_ACP,
        carry,
        read_pipe_available_raw(pipe, nullptr, false),
        false
    );
}

std::string read_console_output(HANDLE pipe, bool block, bool* eof, std::string* carry) {
    *eof = false;
    if (block) {
        return decode_console_output_with_code_pages(
            primary_console_output_code_page(),
            CP_ACP,
            carry,
            read_blocking_raw(pipe, eof),
            false
        );
    }

    return decode_console_output_with_code_pages(
        primary_console_output_code_page(),
        CP_ACP,
        carry,
        read_pipe_available_raw(pipe, eof, false),
        false
    );
}

std::string decode_console_output_chunk(const std::string& raw, std::string* carry) {
    return decode_console_output_with_code_pages(
        primary_console_output_code_page(),
        CP_ACP,
        carry,
        raw,
        false
    );
}

std::string flush_console_output_carry(std::string* carry) {
    return decode_console_output_with_code_pages(
        primary_console_output_code_page(),
        CP_ACP,
        carry,
        "",
        true
    );
}

#ifdef REMOTE_EXEC_CPP_TESTING
std::string utf8_from_windows_wide_for_test(const std::wstring& wide) {
    return utf8_from_wide(wide);
}

std::string utf8_from_windows_code_page_for_test(unsigned int code_page, const std::string& raw) {
    return utf8_from_code_page(static_cast<UINT>(code_page), raw);
}

std::string decode_console_output_for_test(
    unsigned int primary_code_page,
    unsigned int fallback_code_page,
    std::string* carry,
    const std::string& raw_chunk,
    bool flush
) {
    return decode_console_output_with_code_pages(
        static_cast<UINT>(primary_code_page),
        static_cast<UINT>(fallback_code_page),
        carry,
        raw_chunk,
        flush
    );
}

std::string decode_utf8_stream_for_test(
    std::string* carry,
    const std::string& raw_chunk,
    bool flush
) {
    return utf8_stream_decode::decode_utf8_stream_chunk(carry, raw_chunk, flush);
}

bool uses_dbcs_byte_boundaries_for_test(unsigned int code_page) {
    return uses_dbcs_byte_boundaries(static_cast<UINT>(code_page));
}

std::size_t complete_dbcs_prefix_for_test(const CPINFO& info, const std::string& raw) {
    return complete_dbcs_prefix(info, raw.data(), raw.size());
}

void carry_incomplete_dbcs_suffix_for_test(
    unsigned int code_page,
    const CPINFO& info,
    std::string* raw,
    std::string* carry
) {
    carry_incomplete_dbcs_suffix(static_cast<UINT>(code_page), info, raw, carry);
}

#endif
