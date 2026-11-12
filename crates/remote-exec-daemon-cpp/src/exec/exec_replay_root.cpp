#include "exec/exec_replay_root.h"

#include <stdexcept>
#include <vector>

#include "platform/path_utils.h"

namespace {

std::string sanitize_component(const std::string& value) {
    std::string sanitized;
    sanitized.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
            || ch == '-' || ch == '_' || ch == '.') {
            sanitized.push_back(ch);
        } else {
            sanitized.push_back('_');
        }
    }
    if (sanitized.empty() || sanitized == "." || sanitized == "..") {
        return "daemon";
    }
    return sanitized;
}

} // namespace

ExecReplayRoot::ExecReplayRoot(
    const ExecReplayConfig& config,
    const std::string& daemon_id,
    const std::string& instance_id
)
    : config_(config), daemon_dir_(sanitize_component(daemon_id)), instance_id_(instance_id),
      mutex_(), prepared_(false) {
}

std::shared_ptr<ExecReplayLog> ExecReplayRoot::open(const std::string& session_id) {
    prepare();
    const std::string instance_dir =
        path_utils::join_path(path_utils::join_path(config_.dir, daemon_dir_), instance_id_);
    const std::string session_dir = path_utils::join_path(instance_dir, session_id);
    path_utils::create_parent_directories(path_utils::join_path(session_dir, "output.log"));
    path_utils::set_path_mode(session_dir, 0700U);
    return std::make_shared<ExecReplayLog>(session_dir, config_.window_bytes);
}

void ExecReplayRoot::prepare() {
    BasicLockGuard lock(mutex_);
    if (prepared_) {
        return;
    }
    const std::string daemon_dir = path_utils::join_path(config_.dir, daemon_dir_);
    path_utils::create_parent_directories(path_utils::join_path(daemon_dir, "instance"));
    path_utils::make_directory_if_missing(daemon_dir);
    path_utils::set_path_mode(daemon_dir, 0700U);

    const std::vector<path_utils::DirectoryEntryInfo> entries =
        path_utils::read_directory_entries(daemon_dir);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].name == instance_id_) {
            continue;
        }
        if (!path_utils::remove_tree(path_utils::join_path(daemon_dir, entries[i].name))) {
            throw std::runtime_error(
                "failed to remove stale exec replay directory `"
                + path_utils::join_path(daemon_dir, entries[i].name) + "`"
            );
        }
    }
    prepared_ = true;
}
