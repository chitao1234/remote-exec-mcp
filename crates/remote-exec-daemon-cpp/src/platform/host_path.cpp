#include "platform/host_path.h"
#include "platform/platform_macro.h"

#include <algorithm>
#include <cctype>

#include "platform/path_utils.h"

namespace host_path {
namespace {

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
std::string windows_drive_alias(const std::string& raw) {
    if (raw.empty() || raw[0] != '/')
        return {};

    const char cygdrive[] = "/cygdrive/";
    const auto prefix_size = sizeof(cygdrive) - 1U;
    std::size_t drive = 1U;
    if (raw.size() >= prefix_size
        && std::equal(
            cygdrive,
            cygdrive + prefix_size,
            raw.begin(),
            [](char lower, unsigned char ch) { return lower == std::tolower(ch); }
        ))
        drive = prefix_size;

    if (raw.size() <= drive || !std::isalpha(static_cast<unsigned char>(raw[drive]))
        || (raw.size() > drive + 1U && raw[drive + 1U] != '/'))
        return {};

    std::size_t tail = drive + 1U;
    while (tail < raw.size() && path_utils::is_separator(raw[tail]))
        ++tail;
    std::string result(1U, static_cast<char>(std::toupper(static_cast<unsigned char>(raw[drive]))));
    result += ":\\";
    result.append(raw, tail, std::string::npos);
    return result;
}
#endif

} // namespace

std::string normalize_input(const std::string& raw) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    std::string path = windows_drive_alias(raw);
    if (path.empty())
        path = raw;
    std::replace(path.begin(), path.end(), '/', '\\');
    return path;
#else
    return raw;
#endif
}

bool resolve_absolute_input(
    const std::string& raw,
    const std::string& windows_posix_root,
    std::string* resolved
) {
    std::string path = normalize_input(raw);
    if (path_utils::is_absolute_path(path)) {
        resolved->swap(path);
        return true;
    }

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    if (!windows_posix_root.empty() && !raw.empty() && raw[0] == '/'
        && (raw.size() == 1U || raw[1] != '/')) {
        *resolved = raw.size() == 1U ? windows_posix_root
                                     : path_utils::join_path(windows_posix_root, raw.substr(1U));
        return true;
    }
#else
    (void)windows_posix_root;
#endif
    return false;
}

std::string resolve_input(
    const std::string& base,
    const std::string& raw,
    const std::string& windows_posix_root
) {
    std::string resolved;
    if (raw.empty() || resolve_absolute_input(raw, windows_posix_root, &resolved))
        return resolved;
    return path_utils::join_path(base, raw);
}

} // namespace host_path
