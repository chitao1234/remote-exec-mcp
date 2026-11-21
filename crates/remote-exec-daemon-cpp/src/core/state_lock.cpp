#include "core/state_lock.h"

#include "platform/path_utils.h"

StateLock::StateLock(const std::string& state_dir, const std::string& lock_name) {
    path_utils::create_parent_directories(path_utils::join_path(state_dir, lock_name));
    path_utils::make_directory_if_missing(state_dir);
    const std::string path = path_utils::join_path(state_dir, lock_name);
    acquire(state_dir, path);
}
