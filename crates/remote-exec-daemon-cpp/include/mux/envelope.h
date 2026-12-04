#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "core/owned_bytes.h"
#include "generated/contract.h"

namespace remote_exec {
namespace mux {

enum class EnvelopeStatus : std::uint8_t {
    Ok,
    Truncated,
    Invalid,
};

struct Envelope {
    contract::MessageKind kind = contract::MessageKind::Error;
    OwnedBytes body;
    std::size_t wire_bytes = 0U;
};

struct EnvelopePiece {
    contract::MessageKind kind = contract::MessageKind::Error;
    OwnedBytes body;
    std::uint64_t body_length = 0U;
    std::size_t wire_bytes = 0U;
    bool first = false;
    bool last = false;
};

// Stream-owned framing for consumers which can process a body incrementally.
// The same canonical header checks apply as for EnvelopeReader; only already
// received body bytes are exposed, with no full declared-length allocation.
class EnvelopePieceReader {
public:
    bool append(OwnedBytes bytes);
    EnvelopeStatus next(std::uint16_t minor, std::size_t max_bytes, EnvelopePiece* piece);
    EnvelopeStatus peek_kind(std::uint16_t minor, contract::MessageKind* kind) const;
    bool pending() const { return active_ || !input_.empty(); }
    std::size_t size() const { return input_.size() + header_bytes_; }
    OwnedBytes take_raw(std::size_t max_bytes);
    void clear();

private:
    OwnedByteQueue input_;
    contract::MessageKind kind_ = contract::MessageKind::Error;
    std::uint64_t length_ = 0U;
    std::uint64_t remaining_ = 0U;
    std::size_t header_bytes_ = 0U;
    bool active_ = false;
};

// One stream owns incomplete input; workers receive only complete messages.
class EnvelopeReader {
public:
    bool append(OwnedBytes bytes);
    EnvelopeStatus next(std::uint16_t minor, Envelope* message);
    std::size_t size() const { return input_.size(); }
    bool empty() const { return input_.empty(); }
    OwnedBytes take_remaining() { return input_.take_all(); }
    void clear() { input_.clear(); }

private:
    OwnedByteQueue input_;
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

#ifdef REMOTE_EXEC_CPP_TESTING
inline bool decode_envelope(
    const OwnedBytes& bytes,
    contract::MessageKind* kind,
    std::vector<std::uint8_t>* body,
    std::size_t* consumed
) {
    return decode_envelope(bytes.flatten(), kind, body, consumed);
}
#endif

// Encodes only the bounded envelope prefix. Empty means the body is too large.
std::vector<std::uint8_t> encode_envelope_prefix(contract::MessageKind kind, std::size_t length);

// Returns an empty buffer when the body would make the envelope exceed
// contract::limits::kMaxEnvelopeBytes.
std::vector<std::uint8_t> encode_envelope(
    contract::MessageKind kind,
    const std::vector<std::uint8_t>& body
);

} // namespace mux
} // namespace remote_exec
