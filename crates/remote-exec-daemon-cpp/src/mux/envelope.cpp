#include "mux/envelope.h"

#include <limits>

namespace remote_exec {
namespace mux {

namespace {

enum class VarintStatus {
    Ok,
    Truncated,
    Invalid,
};

VarintStatus read_varint(
    const std::vector<std::uint8_t>& input,
    std::uint64_t* value,
    std::size_t* prefix
) {
    std::uint64_t result = 0U;
    for (std::size_t index = 0U; index < 10U; ++index) {
        if (index >= input.size()) {
            return VarintStatus::Truncated;
        }
        const std::uint8_t byte = input[index];
        if (index == 9U && byte > 1U) {
            return VarintStatus::Invalid;
        }
        result |= static_cast<std::uint64_t>(byte & 0x7fU) << (index * 7U);
        if ((byte & 0x80U) == 0U) {
            if (index != 0U && byte == 0U) {
                return VarintStatus::Invalid;
            }
            *value = result;
            *prefix = index + 1U;
            return VarintStatus::Ok;
        }
    }
    return VarintStatus::Invalid;
}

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

} // namespace

EnvelopeStatus decode_envelope_status(
    const std::vector<std::uint8_t>& input,
    contract::MessageKind* kind,
    std::vector<std::uint8_t>* body,
    std::size_t* consumed
) {
    if (kind == nullptr || body == nullptr || consumed == nullptr) {
        return EnvelopeStatus::Invalid;
    }

    std::uint64_t length = 0U;
    std::size_t prefix = 0U;
    const VarintStatus varint = read_varint(input, &length, &prefix);
    if (varint == VarintStatus::Truncated) {
        return EnvelopeStatus::Truncated;
    }
    if (varint == VarintStatus::Invalid) {
        return EnvelopeStatus::Invalid;
    }
    if (length == 0U || length > static_cast<std::uint64_t>(contract::limits::kMaxEnvelopeBytes)) {
        return EnvelopeStatus::Invalid;
    }
    if (length > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max() - prefix)) {
        return EnvelopeStatus::Invalid;
    }

    const std::size_t end = prefix + static_cast<std::size_t>(length);
    if (input.size() < end) {
        return EnvelopeStatus::Truncated;
    }

    contract::MessageKind parsed = contract::MessageKind::Error;
    if (!contract::message_kind_from_id(input[prefix], &parsed)) {
        return EnvelopeStatus::Invalid;
    }

    body->assign(
        input.begin() + static_cast<std::ptrdiff_t>(prefix + 1U),
        input.begin() + static_cast<std::ptrdiff_t>(end)
    );
    *kind = parsed;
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

std::vector<std::uint8_t> encode_envelope(
    contract::MessageKind kind,
    const std::vector<std::uint8_t>& body
) {
    const std::uint64_t total = static_cast<std::uint64_t>(body.size()) + 1U;
    if (total > static_cast<std::uint64_t>(contract::limits::kMaxEnvelopeBytes)) {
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
