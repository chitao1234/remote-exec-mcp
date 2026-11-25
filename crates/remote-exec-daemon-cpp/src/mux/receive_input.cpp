#include "mux/receive_input.h"

#include <algorithm>
#include <cassert>
#include <utility>

namespace remote_exec {
namespace mux {

ReceiveInput::ReceiveInput(std::uint32_t stream_id, Consume consume)
    : stream_id_(stream_id), consume_(std::move(consume)) {
}

bool ReceiveInput::append(OwnedBytes bytes) {
    const auto count = bytes.size();
    resident_ += count;
    uncredited_ += count;
    return reader_.append(std::move(bytes));
}

void ReceiveInput::settle() {
    const auto held = resident_ > assembly_capacity_ ? resident_ - assembly_capacity_ : 0U;
    if (uncredited_ > held) {
        const auto released = uncredited_ - held;
        uncredited_ -= released;
        if (consume_)
            consume_(stream_id_, released);
    }
}

void ReceiveInput::complete(std::size_t wire_bytes) {
    assert(wire_bytes <= resident_);
    resident_ -= wire_bytes;
    settle();
}

EnvelopeStatus ReceiveInput::next(
    std::uint16_t minor,
    Envelope* message,
    const std::uint64_t* raw_length
) {
    for (;;) {
        EnvelopePiece piece;
        const auto status = reader_.next(minor, 256U * 1024U, &piece);
        if (status != EnvelopeStatus::Ok)
            return status;
        if (!assembly_) {
            assert(piece.first);
            if (raw_length
                && (piece.kind != contract::MessageKind::RawData
                    || piece.body_length != *raw_length))
                return EnvelopeStatus::Invalid;
            assembly_.reset(new Envelope());
            assembly_->kind = piece.kind;
            assembly_capacity_ =
                static_cast<std::size_t>(piece.body_length) + piece.wire_bytes - piece.body.size();
        }
        assembly_->wire_bytes += piece.wire_bytes;
        assembly_body_.append(std::move(piece.body));
        // Only the current validated complete frame has assembly capacity.
        // This also permits frames larger than the native initial window.
        settle();
        if (!piece.last)
            continue;
        assembly_->body = assembly_body_.take_all();
        *message = std::move(*assembly_);
        assembly_.reset();
        assembly_capacity_ = 0U;
        settle();
        if (message->kind != contract::MessageKind::RawData)
            message->body.make_contiguous();
        return EnvelopeStatus::Ok;
    }
}

EnvelopeStatus ReceiveInput::next_piece(
    std::uint16_t minor,
    std::size_t max_bytes,
    EnvelopePiece* piece
) {
    assert(!assembly_);
    return reader_.next(minor, max_bytes, piece);
}

OwnedBytes ReceiveInput::take_raw(std::size_t max_bytes) {
    assert(!assembly_);
    return reader_.take_raw(max_bytes);
}

EnvelopeStatus ReceiveInput::next_data(
    std::uint16_t minor,
    std::size_t max_bytes,
    EnvelopePiece* piece
) {
    contract::MessageKind kind;
    if (!assembly_) {
        const auto status = reader_.peek_kind(minor, &kind);
        if (status != EnvelopeStatus::Ok)
            return status;
        if (kind == contract::MessageKind::RawData)
            return next_piece(minor, max_bytes, piece);
    }
    Envelope message;
    const auto status = next(minor, &message);
    if (status != EnvelopeStatus::Ok)
        return status;
    piece->kind = message.kind;
    piece->body_length = message.body.size();
    piece->body = std::move(message.body);
    piece->wire_bytes = message.wire_bytes;
    piece->first = piece->last = true;
    return EnvelopeStatus::Ok;
}

void ReceiveInput::clear() {
    reader_.clear();
    assembly_.reset();
    assembly_body_.clear();
    assembly_capacity_ = 0U;
    resident_ = 0U;
    settle();
}

FiniteBodyInput::FiniteBodyInput(std::shared_ptr<ReceiveInput> input, std::uint64_t expected)
    : input_(std::move(input)), expected_(expected) {
}

FiniteBodyInput::Step FiniteBodyInput::next(
    std::uint16_t minor,
    std::size_t max_bytes,
    EnvelopePiece* piece
) {
    const auto status = input_->next_piece(minor, max_bytes, piece);
    if (status == EnvelopeStatus::Invalid)
        return Step::Invalid;
    if (status == EnvelopeStatus::Truncated) {
        if (!input_->peer_fin())
            return Step::Waiting;
        if (input_->pending())
            return Step::Invalid;
        return received_ != expected_ ? Step::LengthMismatch : Step::End;
    }
    if (piece->kind != contract::MessageKind::RawData)
        return Step::UnexpectedFrame;
    if (piece->first && piece->body_length > expected_ - received_)
        return Step::LimitExceeded;
    received_ += piece->body.size();
    return Step::Data;
}

} // namespace mux
} // namespace remote_exec
