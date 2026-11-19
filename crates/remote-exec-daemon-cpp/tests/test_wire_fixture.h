#pragma once

// Test fixtures remain readable JSON, but every business frame is sent and
// checked as typed ID-TLV. Invalid fixtures produce a malformed TLV field;
// they never fall back to a default-constructed valid request.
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
        return std::vector<std::uint8_t>{0U};
    return remote_exec::id_tlv::encode(value, minor);
}
// Public aliases are asserted only in test views; production keeps typed facts.
inline Json project(Json value) {
    if (value.is_array()) {
        for (auto& child : value)
            child = project(std::move(child));
        return value;
    }
    if (!value.is_object())
        return value;
    for (auto& child : value)
        child = project(std::move(child));
    if (!value.contains("code") || !value.contains("message"))
        return value;
    Json& details = value["details"];
    if (!details.is_object())
        details = Json::object();
    if (value.contains("system")) {
        const auto& system = value["system"];
        details["system_error"] = system.at("kind");
        if (system.contains("os_code"))
            details["os_code"] = system["os_code"];
        if (system.contains("endpoint")) {
            details["endpoint"] = system["endpoint"];
            if (system.at("kind") == "address_in_use")
                details["address_in_use"] = system["endpoint"];
        }
    }
    if (value.contains("quota")) {
        const auto& quota = value["quota"];
        details["limit"] = quota.at("scope");
        details["resource"] = quota.at("resource");
        if (quota.contains("same_owner_sessions"))
            details["same_owner_sessions"] = quota["same_owner_sessions"];
    }
    if (value.contains("transfer")) {
        const auto& transfer = value["transfer"];
        const auto& outcome = transfer.at("outcome");
        if (outcome.at("kind") == "snapshot") {
            const auto& partial = outcome.at("value");
            details["partial"] = partial;
            for (const auto& pair : std::vector<std::pair<std::string, std::string>>{
                     {"entries", "entries_copied"},
                     {"files", "files_copied"},
                     {"directories", "directories_copied"},
                     {"bytes", "bytes_copied"},
                     {"destination_state", "destination_state"},
                     {"committed_roots", "committed_paths"}
                 })
                details[pair.second] = partial.at(pair.first);
        } else {
            details["destination_outcome"] = "unconfirmed";
            details["destination_may_have_changed"] = true;
        }
        if (transfer.contains("cleanup_error"))
            details["cleanup_error"] = transfer["cleanup_error"];
    }
    value.erase("system");
    value.erase("quota");
    value.erase("transfer");
    return value;
}

template <typename T> Json json_value(const std::vector<std::uint8_t>& body, std::uint16_t minor) {
    T value;
    std::string error;
    if (!remote_exec::id_tlv::decode(body, &value, minor, &error))
        throw std::runtime_error("invalid typed test response: " + error);
    return project(remote_exec::wire::encode(value));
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
        return std::vector<std::uint8_t>{0U};
    std::string error;
    if (kind == MessageKind::Hello) {
        remote_exec::wire::Hello hello;
        if (!remote_exec::wire::decode(value, &hello, &error))
            return std::vector<std::uint8_t>{0U};
        return remote_exec::mux::handshake_codec::encode_hello(hello);
    }
    if (kind == MessageKind::Welcome) {
        remote_exec::wire::Welcome welcome;
        if (!remote_exec::wire::decode(value, &welcome, &error))
            return std::vector<std::uint8_t>{0U};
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
