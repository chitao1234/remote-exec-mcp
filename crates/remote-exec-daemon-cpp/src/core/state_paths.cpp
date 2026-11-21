#include "core/state_paths.h"

#include "state_paths_internal.h"

#include "core/config.h"
#include "platform/path_utils.h"

ExecReplayConfig default_exec_replay_config() {
    ExecReplayConfig config;
    config.dir = path_utils::join_path(state_paths_detail::replay_root(), "replay");
    return config;
}

std::string daemon_state_dir(const DaemonConfig& config) {
    if (!config.state_dir.empty()) {
        return config.state_dir;
    }
    std::string root = state_paths_detail::state_root();
    if (root.empty()) {
        root = ".remote-exec-state";
    }
    return path_utils::join_path(path_utils::join_path(root, "daemon"), config.daemon_id);
}
