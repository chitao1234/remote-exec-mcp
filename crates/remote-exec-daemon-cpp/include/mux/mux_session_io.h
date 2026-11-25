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
        using Payload = typename remote_exec::contract::MessageTraits<Kind>::Payload;
        std::string error;
        if (!remote_exec::id_tlv::Codec<Payload>::check(value, minor, &error))
            throw std::invalid_argument(error);
        const auto length = remote_exec::id_tlv::Codec<Payload>::size(value, minor);
        auto bytes = remote_exec::mux::encode_envelope_prefix(Kind, length);
        const auto prefix = bytes.size();
        if (!prefix)
            throw std::length_error("message exceeds the envelope limit");
        bytes.reserve(prefix + length);
        remote_exec::id_tlv::Codec<Payload>::write(&bytes, value, minor);
        return EncodedMessage(Kind, OwnedBytes(std::move(bytes)), prefix);
    }
    template <remote_exec::contract::MessageKind Kind>
    static EncodedMessage owned(
        typename remote_exec::contract::MessageTraits<Kind>::Payload&& value,
        std::uint16_t minor
    ) {
        return from_body(Kind, remote_exec::id_tlv::encode_owned(std::move(value), minor));
    }
    static EncodedMessage raw_data(std::vector<std::uint8_t>&& body) {
        return from_body(remote_exec::contract::MessageKind::RawData, OwnedBytes(std::move(body)));
    }
    static EncodedMessage raw_data(std::string&& body) {
        return from_body(remote_exec::contract::MessageKind::RawData, OwnedBytes(std::move(body)));
    }
    static OwnedBytes raw_data_envelope(std::vector<std::uint8_t>&& body, std::uint16_t minor) {
        return raw_data(std::move(body)).take_envelope(minor);
    }
    static EncodedMessage welcome(const remote_exec::wire::Welcome& value) {
        return from_body(
            remote_exec::contract::MessageKind::Welcome,
            OwnedBytes(remote_exec::mux::handshake_codec::encode_welcome(value))
        );
    }
    static EncodedMessage from_body(remote_exec::contract::MessageKind kind, OwnedBytes body) {
        auto prefix = remote_exec::mux::encode_envelope_prefix(kind, body.size());
        const auto length = prefix.size();
        if (!length)
            throw std::length_error("message exceeds the envelope limit");
        OwnedBytes frame(std::move(prefix));
        frame.append(std::move(body));
        return EncodedMessage(kind, std::move(frame), length);
    }
    remote_exec::contract::MessageKind kind() const { return kind_; }
    OwnedBytes take_envelope(std::uint16_t minor) {
        if (!message_allowed(kind_, minor))
            throw std::invalid_argument("message kind requires a newer protocol minor");
        if (frame_.size() - prefix_ >= remote_exec::contract::message_max_envelope_bytes(kind_))
            return {};
        return std::move(frame_);
    }
#ifdef REMOTE_EXEC_CPP_TESTING
    std::vector<std::uint8_t> body() const {
        return frame_.slice(prefix_, frame_.size() - prefix_).flatten();
    }
#endif
private:
    EncodedMessage(remote_exec::contract::MessageKind kind, OwnedBytes frame, std::size_t prefix)
        : kind_(kind), frame_(std::move(frame)), prefix_(prefix) {}
    remote_exec::contract::MessageKind kind_;
    OwnedBytes frame_;
    std::size_t prefix_;
};

template <remote_exec::contract::MessageKind Kind>
EncodedMessage encode_message(
    const typename remote_exec::contract::MessageTraits<Kind>::Payload& value,
    std::uint16_t minor
) {
    return EncodedMessage::typed<Kind>(value, minor);
}

template <>
inline EncodedMessage encode_message<remote_exec::contract::MessageKind::Error>(
    const remote_exec::wire::Error& value,
    std::uint16_t minor
) {
    auto facts = value;
    facts.message.clear();
    if (facts.transfer.has && facts.transfer.value.cleanup_error.has)
        facts.transfer.value.cleanup_error.value.message.clear();
    if (facts.forward_cleanup.has) {
        for (auto& side : facts.forward_cleanup.value.unconfirmed)
            side.error.message.clear();
    }
    return EncodedMessage::typed<remote_exec::contract::MessageKind::Error>(facts, minor);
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

template <remote_exec::contract::MessageKind Kind>
bool decode_message(
    const OwnedBytes& body,
    typename remote_exec::contract::MessageTraits<Kind>::Payload* value,
    std::uint16_t minor,
    std::string* error
) {
    if (!message_allowed(Kind, minor))
        return remote_exec::id_tlv::invalid(error, "message kind requires a newer protocol minor");
    using Payload = typename remote_exec::contract::MessageTraits<Kind>::Payload;
    if (!body.contiguous()) {
        const auto bytes = body.flatten();
        return decode_message<Kind>(bytes, value, minor, error);
    }
    Payload decoded;
    const auto view = body.front();
    if (!remote_exec::id_tlv::Codec<Payload>::read(
            remote_exec::id_tlv::View{view.data, view.size},
            &decoded,
            minor,
            error
        ))
        return false;
    *value = std::move(decoded);
    return true;
}

template <remote_exec::contract::MessageKind Kind>
bool decode_message(
    remote_exec::contract::MessageKind received,
    const OwnedBytes& body,
    typename remote_exec::contract::MessageTraits<Kind>::Payload* value,
    std::uint16_t minor,
    std::string* error
) {
    if (received != Kind)
        return remote_exec::id_tlv::invalid(error, "unexpected message kind");
    return decode_message<Kind>(body, value, minor, error);
}

} // namespace mux_session_detail
