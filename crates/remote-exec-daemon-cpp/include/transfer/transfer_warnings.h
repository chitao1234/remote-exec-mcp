#pragma once

#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

// Diagnostics must leave room for the actual filesystem outcome in the final
// envelope. This budget is local; it is not advertised as a transfer limit.
template <typename Warning>
void append_transfer_warning(std::vector<Warning>& warnings, const Warning& warning) {
    const char* omitted_code = "transfer_warnings_omitted";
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
        Warning summary;
        summary.code = omitted_code;
        warnings.push_back(summary);
    }
    if (omitted < std::numeric_limits<std::uint64_t>::max())
        ++omitted;
    std::ostringstream message;
    message << "Omitted " << omitted << " additional transfer warnings.";
    warnings.back().message = message.str();
}
