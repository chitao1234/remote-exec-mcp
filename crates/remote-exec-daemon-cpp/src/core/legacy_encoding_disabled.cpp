#include "core/legacy_encoding.h"

#ifndef REMOTE_EXEC_CPP_HAS_TEXT_ENCODING
// Without the text encoding feature the daemon only handles UTF-8, so no
// conversion is available and the label lookup always fails.
bool legacy_encoding_from_label(const std::string&, LegacyEncoding* out) {
    out->id = LEGACY_ENCODING_NONE;
    out->single_byte_index = 0U;
    return false;
}

const char* legacy_encoding_name(const LegacyEncoding&) {
    return "unknown";
}

bool legacy_encoding_decode(const LegacyEncoding&, const std::string&, std::string*) {
    return false;
}

bool legacy_encoding_decode(const LegacyEncoding&, const char*, std::size_t, std::string*) {
    return false;
}

bool legacy_encoding_encode(const LegacyEncoding&, const std::string&, std::string*) {
    return false;
}

bool legacy_encoding_encode(const LegacyEncoding&, const char*, std::size_t, std::string*) {
    return false;
}

Iso2022JpDecoder::Iso2022JpDecoder() : state_(0), lead_(0U), saw_jis0208_(false) {
}

bool Iso2022JpDecoder::feed(const char*, std::size_t, bool, std::string* utf8_out) {
    utf8_out->clear();
    return false;
}

Iso2022JpEncoder::Iso2022JpEncoder() : state_(0) {
}

bool Iso2022JpEncoder::feed(const char*, std::size_t, bool, std::string* bytes_out) {
    bytes_out->clear();
    return false;
}

#endif
