#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "generated/contract.h"

namespace remote_exec {
namespace mux {

enum class EnvelopeStatus {
    Ok,
    Truncated,
    Invalid,
};

// Decode one `varint(kind + body len) | kind | body` envelope. The caller keeps
// the consumed prefix and retries with more input when the result is Truncated.
EnvelopeStatus decode_envelope_status(
    const std::vector<std::uint8_t>& input,
    contract::MessageKind* kind,
    std::vector<std::uint8_t>* body,
    std::size_t* consumed
);

// No-exception convenience wrapper. Returns false for truncated or invalid
// input; callers that need to distinguish the two use decode_envelope_status.
bool decode_envelope(
    const std::vector<std::uint8_t>& input,
    contract::MessageKind* kind,
    std::vector<std::uint8_t>* body,
    std::size_t* consumed
);

// Returns an empty buffer when the body would make the envelope exceed
// contract::limits::kMaxEnvelopeBytes.
std::vector<std::uint8_t> encode_envelope(
    contract::MessageKind kind,
    const std::vector<std::uint8_t>& body
);

} // namespace mux
} // namespace remote_exec
