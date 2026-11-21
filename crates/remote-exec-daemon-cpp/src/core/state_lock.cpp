#include "core/state_lock.h"

#include <cstdlib>

#include "platform/path_utils.h"

ExecReplayConfig default_exec_replay_config() {
    ExecReplayConfig config;
    std::string root;
#ifdef _WIN32
    const char* local = std::getenv("LOCALAPPDATA");
    if (local == nullptr) {
        local = std::getenv("APPDATA");
    }
    if (local != nullptr && local[0] != '\0') {
        root = path_utils::join_path(local, "remote-exec");
    } else {
        const char* temp = std::getenv("TEMP");
        if (temp == nullptr) {
            temp = std::getenv("TMP");
        }
        root = temp != nullptr && temp[0] != '\0' ? temp : ".";
    }
#else
    const char* state = std::getenv("XDG_STATE_HOME");
    if (state != nullptr && state[0] != '\0') {
        root = path_utils::join_path(state, "remote-exec");
    } else {
        const char* home = std::getenv("HOME");
        if (home != nullptr && home[0] != '\0') {
            root = path_utils::join_path(home, ".local/state/remote-exec");
        } else {
            const char* temp = std::getenv("TMPDIR");
            root = path_utils::join_path(
                temp != nullptr && temp[0] != '\0' ? temp : "/tmp",
                "remote-exec"
            );
        }
    }
#endif
    config.dir = path_utils::join_path(root, "replay");
    return config;
}

std::string platform_state_root() {
#ifdef _WIN32
    const char* base = std::getenv("LOCALAPPDATA");
    if (base == nullptr || *base == '\0') {
        base = std::getenv("APPDATA");
    }
    if (base == nullptr || *base == '\0') {
        return std::string();
    }
    return path_utils::join_path(path_utils::join_path(base, "remote-exec"), "");
#else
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
#endif
}

std::string daemon_state_dir(const DaemonConfig& config) {
    if (!config.state_dir.empty()) {
        return config.state_dir;
    }
    std::string root = platform_state_root();
    if (root.empty()) {
        root = ".remote-exec-state";
    }
    return path_utils::join_path(path_utils::join_path(root, "daemon"), config.daemon_id);
}

StateLock::StateLock(const std::string& state_dir, const std::string& lock_name) {
    path_utils::create_parent_directories(path_utils::join_path(state_dir, lock_name));
    path_utils::make_directory_if_missing(state_dir);
    const std::string path = path_utils::join_path(state_dir, lock_name);
    acquire(state_dir, path);
}
