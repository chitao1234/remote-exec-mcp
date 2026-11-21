#include "state_paths_internal.h"

#include <cstdlib>

#include "platform/path_utils.h"

namespace state_paths_detail {

std::string replay_root() {
    // An empty LOCALAPPDATA selects the temporary directory for replay.
    const char* local = std::getenv("LOCALAPPDATA");
    if (local == nullptr) {
        local = std::getenv("APPDATA");
    }
    if (local != nullptr && *local != '\0') {
        return path_utils::join_path(local, "remote-exec");
    }
    const char* temp = std::getenv("TEMP");
    if (temp == nullptr) {
        temp = std::getenv("TMP");
    }
    return temp != nullptr && *temp != '\0' ? temp : ".";
}

std::string state_root() {
    const char* base = std::getenv("LOCALAPPDATA");
    if (base == nullptr || *base == '\0') {
        base = std::getenv("APPDATA");
    }
    if (base == nullptr || *base == '\0') {
        return std::string();
    }
    return path_utils::join_path(path_utils::join_path(base, "remote-exec"), "");
}

} // namespace state_paths_detail
