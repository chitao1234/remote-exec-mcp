#include "state_paths_internal.h"

#include <cstdlib>

#include "platform/path_utils.h"

namespace state_paths_detail {

std::string replay_root() {
    const char* state = std::getenv("XDG_STATE_HOME");
    if (state != nullptr && *state != '\0') {
        return path_utils::join_path(state, "remote-exec");
    }
    const char* home = std::getenv("HOME");
    if (home != nullptr && *home != '\0') {
        return path_utils::join_path(home, ".local/state/remote-exec");
    }
    const char* temp = std::getenv("TMPDIR");
    return path_utils::join_path(temp != nullptr && *temp != '\0' ? temp : "/tmp", "remote-exec");
}

std::string state_root() {
    const char* xdg = std::getenv("XDG_STATE_HOME");
    if (xdg != nullptr && *xdg != '\0') {
        return path_utils::join_path(xdg, "remote-exec");
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') {
        return std::string();
    }
    return path_utils::join_path(
        path_utils::join_path(path_utils::join_path(home, ".local"), "state"),
        "remote-exec"
    );
}

} // namespace state_paths_detail
