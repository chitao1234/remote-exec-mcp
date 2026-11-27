#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace utf8_text {

inline std::string replacement() {
    return "\xEF\xBF\xBD";
}

inline bool is_continuation_byte(unsigned char ch) {
    return (ch & 0xC0U) == 0x80U;
}

// Returns 1 for ASCII, 2-4 for a valid lead byte, and 0 for an invalid lead.
inline std::size_t sequence_length(unsigned char ch) {
    if (ch < 0x80U) {
        return 1U;
    }
    if (ch >= 0xC2U && ch <= 0xDFU) {
        return 2U;
    }
    if (ch >= 0xE0U && ch <= 0xEFU) {
        return 3U;
    }
    if (ch >= 0xF0U && ch <= 0xF4U) {
        return 4U;
    }
    return 0U;
}

inline bool is_valid_sequence_byte(unsigned char lead, std::size_t offset, unsigned char ch) {
    if (offset > 1U) {
        return is_continuation_byte(ch);
    }
    if (lead == 0xE0U) {
        return ch >= 0xA0U && ch <= 0xBFU;
    }
    if (lead >= 0xE1U && lead <= 0xECU) {
        return is_continuation_byte(ch);
    }
    if (lead == 0xEDU) {
        return ch >= 0x80U && ch <= 0x9FU;
    }
    if (lead >= 0xEEU && lead <= 0xEFU) {
        return is_continuation_byte(ch);
    }
    if (lead == 0xF0U) {
        return ch >= 0x90U && ch <= 0xBFU;
    }
    if (lead >= 0xF1U && lead <= 0xF3U) {
        return is_continuation_byte(ch);
    }
    if (lead == 0xF4U) {
        return ch >= 0x80U && ch <= 0x8FU;
    }
    return is_continuation_byte(ch);
}

// Strict UTF-8 validation without allocating a decoded string.
inline bool valid(const std::uint8_t* bytes, std::size_t size) {
    for (std::size_t offset = 0U; offset < size;) {
        const unsigned char lead = bytes[offset];
        const std::size_t length = sequence_length(lead);
        if (length == 0U || length > size - offset)
            return false;
        for (std::size_t index = 1U; index < length; ++index) {
            if (!is_valid_sequence_byte(lead, index, bytes[offset + index]))
                return false;
        }
        offset += length;
    }
    return true;
}

// Native POSIX names and exception text can contain arbitrary bytes. This is
// display text only: never feed the escaped result back into a filesystem call.
inline std::string diagnostic(const std::string& bytes) {
    std::string text;
    text.reserve(bytes.size());
    const char hex[] = "0123456789ABCDEF";
    for (std::size_t offset = 0U; offset < bytes.size();) {
        const auto lead = static_cast<unsigned char>(bytes[offset]);
        const auto length = sequence_length(lead);
        bool complete = length != 0U && length <= bytes.size() - offset;
        for (std::size_t index = 1U; complete && index < length; ++index)
            complete = is_valid_sequence_byte(
                lead,
                index,
                static_cast<unsigned char>(bytes[offset + index])
            );
        if (complete) {
            text.append(bytes, offset, length);
            offset += length;
        } else {
            text += "\\x";
            text.push_back(hex[lead >> 4U]);
            text.push_back(hex[lead & 0x0FU]);
            ++offset;
        }
    }
    return text;
}

inline unsigned int decode_codepoint(const std::string& utf8) {
    if (utf8.empty()) {
        return 0U;
    }
    const unsigned char first = static_cast<unsigned char>(utf8[0]);
    if ((first & 0x80U) == 0U) {
        return first;
    }
    if ((first & 0xE0U) == 0xC0U && utf8.size() >= 2U) {
        return ((first & 0x1FU) << 6U) | (static_cast<unsigned char>(utf8[1]) & 0x3FU);
    }
    if ((first & 0xF0U) == 0xE0U && utf8.size() >= 3U) {
        return ((first & 0x0FU) << 12U) | ((static_cast<unsigned char>(utf8[1]) & 0x3FU) << 6U)
               | (static_cast<unsigned char>(utf8[2]) & 0x3FU);
    }
    if ((first & 0xF8U) == 0xF0U && utf8.size() >= 4U) {
        return ((first & 0x07U) << 18U) | ((static_cast<unsigned char>(utf8[1]) & 0x3FU) << 12U)
               | ((static_cast<unsigned char>(utf8[2]) & 0x3FU) << 6U)
               | (static_cast<unsigned char>(utf8[3]) & 0x3FU);
    }
    return 0U;
}

inline bool is_combining_codepoint(unsigned int codepoint) {
    return (codepoint >= 0x0300U && codepoint <= 0x036FU)
           || (codepoint >= 0x1AB0U && codepoint <= 0x1AFFU)
           || (codepoint >= 0x1DC0U && codepoint <= 0x1DFFU)
           || (codepoint >= 0x20D0U && codepoint <= 0x20FFU)
           || (codepoint >= 0xFE20U && codepoint <= 0xFE2FU);
}

inline bool is_wide_codepoint(unsigned int codepoint) {
    if (codepoint >= 0x1100U
        && (codepoint <= 0x115FU || codepoint == 0x2329U || codepoint == 0x232AU
            || (codepoint >= 0x2E80U && codepoint <= 0xA4CFU && codepoint != 0x303FU)
            || (codepoint >= 0xAC00U && codepoint <= 0xD7A3U)
            || (codepoint >= 0xF900U && codepoint <= 0xFAFFU)
            || (codepoint >= 0xFE10U && codepoint <= 0xFE19U)
            || (codepoint >= 0xFE30U && codepoint <= 0xFE6FU)
            || (codepoint >= 0xFF00U && codepoint <= 0xFF60U)
            || (codepoint >= 0xFFE0U && codepoint <= 0xFFE6U))) {
        return true;
    }
    return codepoint >= 0x1F300U && codepoint <= 0x1FAFFU;
}

inline unsigned int display_width(unsigned int codepoint) {
    if (codepoint == 0U) {
        return 1U;
    }
    if (is_combining_codepoint(codepoint)) {
        return 0U;
    }
    if (is_wide_codepoint(codepoint)) {
        return 2U;
    }
    return 1U;
}

} // namespace utf8_text
