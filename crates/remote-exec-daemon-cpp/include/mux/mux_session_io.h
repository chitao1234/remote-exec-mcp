#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "generated/contract.h"
#include "mux/envelope.h"

namespace mux_session_detail {

const std::size_t MAX_STREAM_INPUT_BYTES =
    static_cast<std::size_t>(remote_exec::contract::limits::kMaxEnvelopeBytes) + 10U;

inline bool message_allowed(remote_exec::contract::MessageKind kind, std::uint16_t minor) {
    return remote_exec::contract::message_kind_since_minor(kind) <= minor;
}

inline remote_exec::mux::EnvelopeStatus decode_protocol_envelope(
    const std::vector<std::uint8_t>& input,
    std::uint16_t minor,
    remote_exec::contract::MessageKind* kind,
    std::vector<std::uint8_t>* body,
    std::size_t* consumed
) {
    const auto status = remote_exec::mux::decode_envelope_status(input, kind, body, consumed);
    return status == remote_exec::mux::EnvelopeStatus::Ok && !message_allowed(*kind, minor)
               ? remote_exec::mux::EnvelopeStatus::Invalid
               : status;
}

inline std::vector<std::uint8_t> encode_protocol_envelope(
    remote_exec::contract::MessageKind kind,
    const std::vector<std::uint8_t>& body,
    std::uint16_t minor
) {
    if (!message_allowed(kind, minor))
        throw std::invalid_argument("message kind requires a newer protocol minor");
    return remote_exec::mux::encode_envelope(kind, body);
}

inline std::string bytes_to_string(const std::vector<std::uint8_t>& bytes) {
    return std::string(bytes.begin(), bytes.end());
}

inline std::vector<std::uint8_t> string_to_bytes(const std::string& value) {
    return std::vector<std::uint8_t>(value.begin(), value.end());
}

} // namespace mux_session_detail
