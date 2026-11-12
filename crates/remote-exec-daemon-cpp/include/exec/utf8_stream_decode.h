#pragma once

#include <cstddef>
#include <string>

#include "core/utf8_text.h"

namespace utf8_stream_decode {

inline std::string replacement_utf8() {
    return utf8_text::replacement();
}

inline bool is_continuation_byte(unsigned char ch) {
    return utf8_text::is_continuation_byte(ch);
}

inline bool is_valid_sequence_byte(unsigned char lead, std::size_t offset, unsigned char ch) {
    return utf8_text::is_valid_sequence_byte(lead, offset, ch);
}

inline std::string decode_utf8_stream_chunk(
    std::string* carry,
    const std::string& raw_chunk,
    bool flush
) {
    std::string raw = *carry;
    raw += raw_chunk;
    carry->clear();

    std::string output;
    for (std::size_t index = 0; index < raw.size();) {
        const unsigned char ch = static_cast<unsigned char>(raw[index]);
        const std::size_t expected = utf8_text::sequence_length(ch);
        if (expected == 1U) {
            output.push_back(static_cast<char>(ch));
            ++index;
            continue;
        }
        if (expected == 0U) {
            output += utf8_text::replacement();
            ++index;
            continue;
        }

        bool valid = true;
        bool incomplete = false;
        for (std::size_t offset = 1U; offset < expected; ++offset) {
            if (index + offset >= raw.size()) {
                incomplete = true;
                break;
            }
            if (!utf8_text::is_valid_sequence_byte(
                    ch,
                    offset,
                    static_cast<unsigned char>(raw[index + offset])
                )) {
                valid = false;
                break;
            }
        }

        if (incomplete) {
            if (!flush) {
                carry->assign(raw, index, raw.size() - index);
                break;
            }
            output += utf8_text::replacement();
            break;
        }

        if (!valid) {
            output += utf8_text::replacement();
            ++index;
            continue;
        }

        output.append(raw, index, expected);
        index += expected;
    }

    return output;
}

} // namespace utf8_stream_decode
