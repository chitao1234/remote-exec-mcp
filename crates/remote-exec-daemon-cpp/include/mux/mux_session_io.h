#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "generated/contract.h"

namespace mux_session_detail {

const std::size_t MAX_STREAM_INPUT_BYTES =
    static_cast<std::size_t>(remote_exec::contract::limits::kMaxEnvelopeBytes) + 10U;

inline std::string bytes_to_string(const std::vector<std::uint8_t>& bytes) {
    return std::string(bytes.begin(), bytes.end());
}

inline std::vector<std::uint8_t> string_to_bytes(const std::string& value) {
    return std::vector<std::uint8_t>(value.begin(), value.end());
}

} // namespace mux_session_detail
