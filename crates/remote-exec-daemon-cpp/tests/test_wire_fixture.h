#pragma once

// JSON adapters are confined to dedicated codec/fixture tests. Invalid fixture
// values fail at construction; malformed wire tests supply their bytes directly.
#include "generated/wire_codecs.h"
#include "generated/wire_tlv.h"
#include "mux/handshake_codec.h"

namespace test_wire_fixture {
using remote_exec::contract::MessageKind;

template <typename T>
std::vector<std::uint8_t> encode_value(const Json& fixture, std::uint16_t minor) {
    T value;
    std::string error;
    if (!remote_exec::wire::decode(fixture, &value, &error))
        throw std::runtime_error("invalid wire fixture: " + error);
    return remote_exec::id_tlv::encode(value, minor);
}
template <typename T> Json json_value(const std::vector<std::uint8_t>& body, std::uint16_t minor) {
    T value;
    std::string error;
    if (!remote_exec::id_tlv::decode(body, &value, minor, &error))
        throw std::runtime_error("invalid typed test response: " + error);
    return remote_exec::wire::encode(value);
}
} // namespace test_wire_fixture

#include "generated/wire_fixture.h"

namespace test_wire_fixture {
// JSON fixtures always describe values. Hello/Welcome use the live bootstrap
// wrappers; generated encode_typed_body_json deliberately omits that preface.
// RawData is the sole case in which fixture is already the payload bytes.
inline std::vector<std::uint8_t> encode_wire_body(MessageKind kind, const std::string& fixture) {
    if (kind == MessageKind::RawData)
        return std::vector<std::uint8_t>(fixture.begin(), fixture.end());
    const Json value = Json::parse(fixture, nullptr, false);
    if (value.is_discarded())
        throw std::runtime_error("invalid JSON wire fixture");
    std::string error;
    if (kind == MessageKind::Hello) {
        remote_exec::wire::Hello hello;
        if (!remote_exec::wire::decode(value, &hello, &error))
            throw std::runtime_error("invalid handshake fixture: " + error);
        return remote_exec::mux::handshake_codec::encode_hello(hello);
    }
    if (kind == MessageKind::Welcome) {
        remote_exec::wire::Welcome welcome;
        if (!remote_exec::wire::decode(value, &welcome, &error))
            throw std::runtime_error("invalid handshake fixture: " + error);
        return remote_exec::mux::handshake_codec::encode_welcome(welcome);
    }
    return encode_typed_body_json(kind, value, remote_exec::contract::kMaxProtocolMinor);
}
inline Json json(MessageKind kind, const std::vector<std::uint8_t>& body) {
    if (kind == MessageKind::Hello) {
        remote_exec::wire::Hello hello;
        std::string error;
        if (!remote_exec::mux::handshake_codec::decode_hello(body, &hello, &error))
            throw std::runtime_error("invalid Hello wire fixture: " + error);
        return remote_exec::wire::encode(hello);
    }
    if (kind == MessageKind::Welcome) {
        remote_exec::wire::Welcome welcome;
        if (!remote_exec::mux::handshake_codec::decode_welcome(body, &welcome))
            throw std::runtime_error("invalid Welcome wire fixture");
        return remote_exec::wire::encode(welcome);
    }
    return decode_typed_body_json(kind, body, remote_exec::contract::kMaxProtocolMinor);
}
} // namespace test_wire_fixture
