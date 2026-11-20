#pragma once

#include <string>

namespace host_path {

// Convert path text at the input boundary, including Windows drive aliases.
std::string normalize_input(const std::string& raw);
bool resolve_absolute_input(
    const std::string& raw,
    const std::string& windows_posix_root,
    std::string* resolved
);
std::string resolve_input(
    const std::string& base,
    const std::string& raw,
    const std::string& windows_posix_root
);

} // namespace host_path
