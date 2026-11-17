#include "codec/base64_codec.h"

std::string base64_encode_bytes(const std::string& bytes) {
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    output.reserve(((bytes.size() + 2U) / 3U) * 4U);
    for (std::size_t offset = 0; offset < bytes.size(); offset += 3U) {
        const unsigned int octet_a = static_cast<unsigned char>(bytes[offset]);
        const unsigned int octet_b =
            offset + 1U < bytes.size() ? static_cast<unsigned char>(bytes[offset + 1U]) : 0U;
        const unsigned int octet_c =
            offset + 2U < bytes.size() ? static_cast<unsigned char>(bytes[offset + 2U]) : 0U;
        const unsigned int triple = (octet_a << 16) | (octet_b << 8) | octet_c;

        output.push_back(alphabet[(triple >> 18) & 0x3f]);
        output.push_back(alphabet[(triple >> 12) & 0x3f]);
        output.push_back(offset + 1U < bytes.size() ? alphabet[(triple >> 6) & 0x3f] : '=');
        output.push_back(offset + 2U < bytes.size() ? alphabet[triple & 0x3f] : '=');
    }
    return output;
}
