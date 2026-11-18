#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "generated/messages.h"
#include "generated/wire_tlv.h"
#include "mux/envelope.h"
#include "mux/handshake_codec.h"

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

// A message's kind and encoded payload are committed together. Runtime callers
// cannot attach an arbitrary payload to a kind; bootstrap and raw data have
// explicit factories because they do not use the ordinary TLV payload codec.
class EncodedMessage {
public:
    template <remote_exec::contract::MessageKind Kind>
    static EncodedMessage typed(
        const typename remote_exec::contract::MessageTraits<Kind>::Payload& value,
        std::uint16_t minor
    ) {
        static_assert(
            remote_exec::contract::MessageTraits<Kind>::kTlv,
            "bootstrap and raw data require their dedicated message codec"
        );
        return EncodedMessage(Kind, remote_exec::id_tlv::encode(value, minor));
    }

    static EncodedMessage raw_data(std::vector<std::uint8_t> body) {
        return EncodedMessage(remote_exec::contract::MessageKind::RawData, std::move(body));
    }

    static std::vector<std::uint8_t> raw_data_envelope(
        const std::vector<std::uint8_t>& body,
        std::uint16_t minor
    ) {
        return envelope(remote_exec::contract::MessageKind::RawData, body, minor);
    }

    static EncodedMessage welcome(const remote_exec::wire::Welcome& value) {
        return EncodedMessage(
            remote_exec::contract::MessageKind::Welcome,
            remote_exec::mux::handshake_codec::encode_welcome(value)
        );
    }

    remote_exec::contract::MessageKind kind() const { return kind_; }
    const std::vector<std::uint8_t>& body() const { return body_; }
    std::vector<std::uint8_t> envelope(std::uint16_t minor) const {
        return envelope(kind_, body_, minor);
    }

private:
    EncodedMessage(remote_exec::contract::MessageKind kind, std::vector<std::uint8_t> body)
        : kind_(kind), body_(std::move(body)) {}

    static std::vector<std::uint8_t> envelope(
        remote_exec::contract::MessageKind kind,
        const std::vector<std::uint8_t>& body,
        std::uint16_t minor
    ) {
        if (!message_allowed(kind, minor))
            throw std::invalid_argument("message kind requires a newer protocol minor");
        return remote_exec::mux::encode_envelope(kind, body);
    }

    remote_exec::contract::MessageKind kind_;
    std::vector<std::uint8_t> body_;
};

template <remote_exec::contract::MessageKind Kind>
EncodedMessage encode_message(
    const typename remote_exec::contract::MessageTraits<Kind>::Payload& value,
    std::uint16_t minor
) {
    return EncodedMessage::typed<Kind>(value, minor);
}

template <remote_exec::contract::MessageKind Kind>
bool decode_message(
    const std::vector<std::uint8_t>& body,
    typename remote_exec::contract::MessageTraits<Kind>::Payload* value,
    std::uint16_t minor,
    std::string* error
) {
    static_assert(
        remote_exec::contract::MessageTraits<Kind>::kTlv,
        "bootstrap and raw data require their dedicated message codec"
    );
    if (!message_allowed(Kind, minor)) {
        if (error)
            *error = "message kind requires a newer protocol minor";
        return false;
    }
    return remote_exec::id_tlv::decode(body, value, minor, error);
}

template <remote_exec::contract::MessageKind Kind>
bool decode_message(
    remote_exec::contract::MessageKind received_kind,
    const std::vector<std::uint8_t>& body,
    typename remote_exec::contract::MessageTraits<Kind>::Payload* value,
    std::uint16_t minor,
    std::string* error
) {
    if (received_kind != Kind) {
        if (error)
            *error = "unexpected message kind";
        return false;
    }
    return decode_message<Kind>(body, value, minor, error);
}

inline std::string bytes_to_string(const std::vector<std::uint8_t>& bytes) {
    return std::string(bytes.begin(), bytes.end());
}

inline std::vector<std::uint8_t> string_to_bytes(const std::string& value) {
    return std::vector<std::uint8_t>(value.begin(), value.end());
}

} // namespace mux_session_detail
