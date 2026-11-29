#pragma once

#include <stdexcept>
#include <string>

namespace path_encoding {

class Error : public std::runtime_error {
public:
    explicit Error(const std::string& message) : std::runtime_error(message) {}
};

// Resolve an explicit iconv codeset, or use the daemon's startup LC_CTYPE.
// UTF-8 is returned when the process uses the C/POSIX locale or conversion
// support was not built. A non-UTF-8 selected codeset must support lossless
// conversion in both directions.
std::string resolve_codeset(const std::string& configured);

// Convert paths crossing the UTF-8 RPC boundary. Filesystem paths held inside
// the daemon remain in native POSIX bytes and must use neither function.
std::string to_native_path(const std::string& utf8, const std::string& codeset);
std::string to_utf8_path(const std::string& native, const std::string& codeset);

// Convert one component, rejecting NUL and path separators in the result.
std::string component_to_native(const std::string& utf8, const std::string& codeset);
std::string component_to_utf8(const std::string& native, const std::string& codeset);

} // namespace path_encoding
