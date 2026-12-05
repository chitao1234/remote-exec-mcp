#pragma once

#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "generated/contract.h"
#include "generated/wire_types.h"

// Diagnostics must leave room for the actual filesystem outcome in the final
// envelope. This budget is local; it is not advertised as a transfer limit.
inline void append_transfer_warning(
    std::vector<remote_exec::wire::TransferWarning>& warnings,
    const remote_exec::wire::TransferWarning& warning
) {
    const char* omitted_code =
        wire_value(remote_exec::contract::WarningCode::TransferWarningsOmitted);
    std::uint64_t omitted = 0U;
    if (!warnings.empty() && warnings.back().code == omitted_code) {
        std::istringstream message(warnings.back().message);
        std::string prefix;
        message >> prefix >> omitted;
    }
    if (omitted == 0U) {
        std::size_t bytes = warning.code.size() + warning.message.size();
        for (const auto& previous : warnings)
            bytes += previous.code.size() + previous.message.size();
        if (warnings.size() < 256U && bytes <= 64U * 1024U) {
            warnings.push_back(warning);
            return;
        }
        remote_exec::wire::TransferWarning summary;
        summary.code = omitted_code;
        warnings.push_back(summary);
    }
    if (omitted < std::numeric_limits<std::uint64_t>::max())
        ++omitted;
    std::ostringstream message;
    message << "Omitted " << omitted << " additional transfer warnings.";
    warnings.back().message = message.str();
}
