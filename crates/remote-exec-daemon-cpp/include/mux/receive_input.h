#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include "mux/envelope.h"

namespace remote_exec {
namespace mux {

// One connection-loop owner accounts for queued input, assembly and work which
// has taken input but has not actually completed. Moving bytes to a worker does
// not free this ownership. Workers return counts to their loop; no destructor
// or cross-thread callback returns native receive credit.
class ReceiveInput {
public:
    using Consume = std::function<void(std::uint32_t, std::size_t)>;
    ReceiveInput(std::uint32_t stream_id, Consume consume);
    bool append(OwnedBytes bytes);
    EnvelopeStatus next(
        std::uint16_t minor,
        Envelope* message,
        const std::uint64_t* raw_length = nullptr
    );
    EnvelopeStatus next_piece(std::uint16_t minor, std::size_t max_bytes, EnvelopePiece* piece);
    // Metadata is one bounded message; only RawData is delivered incrementally.
    EnvelopeStatus next_data(std::uint16_t minor, std::size_t max_bytes, EnvelopePiece* piece);
    OwnedBytes take_raw(std::size_t max_bytes);
    void complete(std::size_t wire_bytes);
    void finish_input() { peer_fin_ = true; }
    bool peer_fin() const { return peer_fin_; }
    bool empty() const { return !reader_.pending() && !assembly_; }
    bool pending() const { return !empty(); }
    std::size_t size() const { return reader_.size(); }
    std::size_t resident_bytes() const { return resident_; }
    std::size_t uncredited_bytes() const { return uncredited_; }
    void clear();

private:
    void settle();
    std::uint32_t stream_id_;
    Consume consume_;
    EnvelopePieceReader reader_;
    std::unique_ptr<Envelope> assembly_;
    OwnedByteQueue assembly_body_;
    std::size_t assembly_capacity_ = 0U;
    std::size_t resident_ = 0U;
    std::size_t uncredited_ = 0U;
    bool peer_fin_ = false;
};

// Only framing/length/FIN validation is shared. Physical write, lease, finish,
// timeout and cleanup stay with the file or exec owner.
class FiniteBodyInput {
public:
    enum class Step : std::uint8_t {
        Data,
        Waiting,
        End,
        Invalid,
        LengthMismatch,
        UnexpectedFrame,
        LimitExceeded
    };
    FiniteBodyInput() = default;
    FiniteBodyInput(std::shared_ptr<ReceiveInput> input, std::uint64_t expected);
    Step next(std::uint16_t minor, std::size_t max_bytes, EnvelopePiece* piece);
    const std::shared_ptr<ReceiveInput>& owner() const { return input_; }

private:
    std::shared_ptr<ReceiveInput> input_;
    std::uint64_t expected_ = 0U;
    std::uint64_t received_ = 0U;
};

} // namespace mux
} // namespace remote_exec
