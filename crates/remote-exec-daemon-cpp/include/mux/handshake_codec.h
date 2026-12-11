#pragma once
#include "generated/contract.h"
#include "generated/messages.h"
#include "generated/wire_tlv.h"
#include <algorithm>

namespace remote_exec {
namespace mux {
namespace handshake_codec {
inline std::vector<std::uint8_t> with_preface(const std::vector<std::uint8_t>& body) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), contract::kProtocolMagic, contract::kProtocolMagic + 8U);
    out.push_back(static_cast<std::uint8_t>(contract::kProtocolMajor & 0xffU));
    out.push_back(static_cast<std::uint8_t>(contract::kProtocolMajor >> 8U));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

inline bool validate_preface(const std::uint8_t* bytes, std::size_t length, std::string* error) {
    if (length < contract::kProtocolPrefaceBytes) {
        *error = "truncated protocol preface: received " + std::to_string(length)
                 + " bytes, expected " + std::to_string(contract::kProtocolPrefaceBytes);
        return false;
    }
    if (!std::equal(bytes, bytes + 8U, contract::kProtocolMagic)) {
        const char hex[] = "0123456789abcdef";
        std::string received;
        for (std::size_t i = 0; i < 8U; ++i) {
            received += hex[bytes[i] >> 4U];
            received += hex[bytes[i] & 0x0fU];
        }
        *error = "invalid protocol magic: received 0x" + received + ", expected "
                 + contract::kProtocolMagic;
        return false;
    }
    const std::uint16_t major =
        static_cast<std::uint16_t>(bytes[8]) | static_cast<std::uint16_t>(bytes[9] << 8U);
    if (major != contract::kProtocolMajor) {
        *error = "unsupported protocol major: received " + std::to_string(major) + ", expected "
                 + std::to_string(contract::kProtocolMajor);
        return false;
    }
    return true;
}

inline bool prefaced_body(
    const std::vector<std::uint8_t>& bytes,
    const std::uint8_t** body,
    std::size_t* size,
    std::string* error
) {
    if (!validate_preface(bytes.data(), bytes.size(), error))
        return false;
    *body = bytes.data() + contract::kProtocolPrefaceBytes;
    *size = bytes.size() - contract::kProtocolPrefaceBytes;
    return true;
}

// Keep Hello baseline encoded while its min/max fields advertise later minors.
inline std::vector<std::uint8_t> encode_hello(const wire::Hello& value) {
    if (value.min_minor > value.max_minor)
        throw std::invalid_argument("invalid protocol minor range");
    return with_preface(id_tlv::encode(value, 0U));
}
inline bool decode_hello(
    const std::vector<std::uint8_t>& bytes,
    wire::Hello* value,
    std::string* error
) {
    const std::uint8_t* body;
    std::size_t size;
    if (!prefaced_body(bytes, &body, &size, error)
        || !id_tlv::Codec<wire::Hello>::read(id_tlv::View{body, size}, value, 0U, error))
        return false;
    if (value->min_minor > value->max_minor) {
        *error = "invalid protocol minor range: received " + std::to_string(value->min_minor)
                 + "..=" + std::to_string(value->max_minor) + ", expected minimum <= maximum";
        return false;
    }
    return true;
}
inline std::vector<std::uint8_t> encode_welcome(const wire::Welcome& value) {
    if (value.protocol_minor < contract::kMinProtocolMinor
        || value.protocol_minor > contract::kMaxProtocolMinor)
        throw std::invalid_argument("unsupported protocol minor");
    return with_preface(id_tlv::encode(value, value.protocol_minor));
}
inline bool decode_welcome(const std::vector<std::uint8_t>& bytes, wire::Welcome* value) {
    const std::uint8_t* body;
    std::size_t size;
    std::string error;
    if (!prefaced_body(bytes, &body, &size, &error))
        return false;
    id_tlv::Reader reader(body, size);
    id_tlv::Field item;
    std::uint16_t minor;
    for (;;) {
        if (reader.next(&item) != id_tlv::Result::Field)
            return false;
        if (item.id == contract::kWelcomeProtocolMinorFieldId) {
            if (!id_tlv::Codec<std::uint16_t>::read(
                    id_tlv::View{item.payload, item.length},
                    &minor,
                    0U,
                    &error
                ))
                return false;
            break;
        }
    }
    if (minor < contract::kMinProtocolMinor || minor > contract::kMaxProtocolMinor)
        return false;
    return id_tlv::Codec<wire::Welcome>::read(id_tlv::View{body, size}, value, minor, &error);
}
} // namespace handshake_codec
} // namespace mux
} // namespace remote_exec
