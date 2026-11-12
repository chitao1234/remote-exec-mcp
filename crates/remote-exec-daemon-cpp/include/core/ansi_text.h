#pragma once

#include <cstdint>

namespace ansi_text {

inline bool is_c0_or_del(unsigned char byte) {
    return byte <= 0x1FU || byte == 0x7FU;
}

inline bool is_csi_parameter(unsigned char byte) {
    return (byte >= 0x30U && byte <= 0x3FU) || byte == ';';
}

inline bool is_csi_final(unsigned char byte) {
    return byte >= 0x40U && byte <= 0x7EU;
}

inline bool is_escape_intermediate(unsigned char byte) {
    return byte >= 0x20U && byte <= 0x2FU;
}

inline bool is_string_control(unsigned char byte) {
    return byte == 'P' || byte == 'X' || byte == '^' || byte == '_';
}

inline bool ends_string(unsigned char byte) {
    return byte == '\\' || byte == 0x07U;
}

} // namespace ansi_text
