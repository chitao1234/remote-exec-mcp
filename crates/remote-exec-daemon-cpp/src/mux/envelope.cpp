#include "mux/envelope.h"

#include <algorithm>
#include <limits>

namespace remote_exec {
namespace mux {

namespace {

void write_varint(std::vector<std::uint8_t>* output, std::uint64_t value) {
    for (;;) {
        std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7fU);
        value >>= 7U;
        if (value != 0U) {
            byte |= 0x80U;
        }
        output->push_back(byte);
        if (value == 0U) {
            return;
        }
    }
}

struct Header {
    contract::MessageKind kind;
    std::uint64_t length;
    std::size_t bytes;
};

EnvelopeStatus read_header(
    const std::uint8_t* prefix,
    std::size_t available,
    std::uint16_t minor,
    Header* header
) {
    std::uint64_t length = 0U;
    for (std::size_t offset = 0U; offset < available && offset < 10U; ++offset) {
        const auto byte = prefix[offset];
        if (offset == 9U && byte > 1U)
            return EnvelopeStatus::Invalid;
        length |= static_cast<std::uint64_t>(byte & 0x7fU) << (offset * 7U);
        if (!(byte & 0x80U)) {
            if ((offset && byte == 0U) || !length || length > contract::kMaxMessageBytes)
                return EnvelopeStatus::Invalid;
            const auto size = offset + 1U;
            if (available <= size)
                return EnvelopeStatus::Truncated;
            contract::MessageKind kind;
            if (!contract::message_kind_from_id(prefix[size], &kind)
                || contract::message_kind_since_minor(kind) > minor
                || length > contract::message_max_envelope_bytes(kind))
                return EnvelopeStatus::Invalid;
            *header = Header{kind, length, size + 1U};
            return EnvelopeStatus::Ok;
        }
    }
    return available >= 10U ? EnvelopeStatus::Invalid : EnvelopeStatus::Truncated;
}

} // namespace

bool EnvelopeReader::append(OwnedBytes bytes) {
    const auto limit = static_cast<std::size_t>(contract::kMaxMessageBytes) + 10U;
    if (input_.size() > limit || bytes.size() > limit - input_.size())
        return false;
    input_.append(std::move(bytes));
    return true;
}

EnvelopeStatus EnvelopeReader::next(std::uint16_t minor, Envelope* message) {
    std::uint8_t prefix[11];
    const auto available = std::min<std::size_t>(input_.size(), sizeof(prefix));
    input_.copy_to(prefix, available);
    Header header;
    const auto status = read_header(prefix, available, minor, &header);
    if (status != EnvelopeStatus::Ok)
        return status;
    const auto total = header.bytes + static_cast<std::size_t>(header.length) - 1U;
    if (total > input_.size()) {
        input_.begin_assembly(total);
        return EnvelopeStatus::Truncated;
    }
    message->kind = header.kind;
    message->wire_bytes = total;
    auto frame = input_.take(total);
    message->body = frame.slice(header.bytes, static_cast<std::size_t>(header.length) - 1U);
    if (header.kind != contract::MessageKind::RawData)
        message->body.make_contiguous();
    return EnvelopeStatus::Ok;
}

bool EnvelopePieceReader::append(OwnedBytes bytes) {
    const auto limit = static_cast<std::size_t>(contract::kMaxMessageBytes) + 10U;
    if (input_.size() > limit || bytes.size() > limit - input_.size())
        return false;
    input_.append(std::move(bytes));
    return true;
}

OwnedBytes EnvelopePieceReader::take_raw(std::size_t max_bytes) {
    return input_.take(std::min(max_bytes, input_.size()));
}

void EnvelopePieceReader::clear() {
    input_.clear();
    active_ = false;
    remaining_ = header_bytes_ = 0U;
}

EnvelopeStatus EnvelopePieceReader::peek_kind(
    std::uint16_t minor,
    contract::MessageKind* kind
) const {
    if (active_) {
        *kind = kind_;
        return EnvelopeStatus::Ok;
    }
    std::uint8_t prefix[11];
    const auto available = std::min<std::size_t>(input_.size(), sizeof(prefix));
    input_.copy_to(prefix, available);
    Header header;
    const auto status = read_header(prefix, available, minor, &header);
    if (status == EnvelopeStatus::Ok)
        *kind = header.kind;
    return status;
}

EnvelopeStatus EnvelopePieceReader::next(
    std::uint16_t minor,
    std::size_t max_bytes,
    EnvelopePiece* piece
) {
    if (!max_bytes)
        return EnvelopeStatus::Invalid;
    if (!active_) {
        std::uint8_t prefix[11];
        const auto available = std::min<std::size_t>(input_.size(), sizeof(prefix));
        input_.copy_to(prefix, available);
        Header header;
        const auto status = read_header(prefix, available, minor, &header);
        if (status != EnvelopeStatus::Ok)
            return status;
        kind_ = header.kind;
        length_ = header.length - 1U;
        remaining_ = length_;
        header_bytes_ = header.bytes;
        (void)input_.take(header.bytes);
        active_ = true;
    }
    if (remaining_ && input_.empty())
        return EnvelopeStatus::Truncated;
    const auto count = static_cast<std::size_t>(
        std::min<std::uint64_t>(remaining_, std::min<std::size_t>(input_.size(), max_bytes))
    );
    piece->kind = kind_;
    piece->body_length = length_;
    piece->first = header_bytes_ != 0U;
    piece->wire_bytes = header_bytes_ + count;
    piece->body = input_.take(count);
    header_bytes_ = 0U;
    remaining_ -= count;
    piece->last = remaining_ == 0U;
    if (piece->last)
        active_ = false;
    return EnvelopeStatus::Ok;
}

EnvelopeStatus decode_envelope_status(
    const std::vector<std::uint8_t>& input,
    contract::MessageKind* kind,
    std::vector<std::uint8_t>* body,
    std::size_t* consumed
) {
    if (kind == nullptr || body == nullptr || consumed == nullptr) {
        return EnvelopeStatus::Invalid;
    }

    Header header;
    const auto status = read_header(
        input.data(),
        std::min<std::size_t>(input.size(), 11U),
        contract::kMaxProtocolMinor,
        &header
    );
    if (status != EnvelopeStatus::Ok)
        return status;
    const auto end = header.bytes + static_cast<std::size_t>(header.length) - 1U;
    if (input.size() < end)
        return EnvelopeStatus::Truncated;

    body->assign(
        input.begin() + static_cast<std::ptrdiff_t>(header.bytes),
        input.begin() + static_cast<std::ptrdiff_t>(end)
    );
    *kind = header.kind;
    *consumed = end;
    return EnvelopeStatus::Ok;
}

bool decode_envelope(
    const std::vector<std::uint8_t>& input,
    contract::MessageKind* kind,
    std::vector<std::uint8_t>* body,
    std::size_t* consumed
) {
    return decode_envelope_status(input, kind, body, consumed) == EnvelopeStatus::Ok;
}

std::vector<std::uint8_t> encode_envelope_prefix(contract::MessageKind kind, std::size_t length) {
    if (length >= contract::message_max_envelope_bytes(kind))
        return {};
    std::vector<std::uint8_t> output;
    output.reserve(11U);
    write_varint(&output, static_cast<std::uint64_t>(length) + 1U);
    output.push_back(contract::message_kind_id(kind));
    return output;
}

std::vector<std::uint8_t> encode_envelope(
    contract::MessageKind kind,
    const std::vector<std::uint8_t>& body
) {
    const std::uint64_t total = static_cast<std::uint64_t>(body.size()) + 1U;
    if (total > contract::message_max_envelope_bytes(kind)) {
        return std::vector<std::uint8_t>();
    }

    std::vector<std::uint8_t> output;
    output.reserve(static_cast<std::size_t>(total) + 10U);
    write_varint(&output, total);
    output.push_back(contract::message_kind_id(kind));
    output.insert(output.end(), body.begin(), body.end());
    return output;
}

} // namespace mux
} // namespace remote_exec
