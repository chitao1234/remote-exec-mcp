#pragma once

#include "core/text_file.h"

inline std::string encode_text(const DetectedTextEncoding& encoding, const std::string& text) {
    std::string encoded;
    encode_text_block(encoding, text, &encoded);
    if (!encoding.bom.empty())
        encoded.insert(0U, encoding.bom);
    return encoded;
}
