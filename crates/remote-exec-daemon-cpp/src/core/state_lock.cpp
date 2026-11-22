#include "core/state_lock.h"

#include "platform/path_utils.h"

StateLock::StateLock(const std::string& state_dir, const std::string& lock_name) {
    const std::string path = path_utils::join_path(state_dir, lock_name);
    path_utils::create_parent_directories(path);
    path_utils::make_directory_if_missing(state_dir);
#ifndef REMOTE_EXEC_CPP_NO_FILE_LOCKS
    acquire(state_dir, path);
#endif
}

#ifdef REMOTE_EXEC_CPP_NO_FILE_LOCKS
StateLock::~StateLock() = default;
FileLock::FileLock(const std::string&) {
}
FileLock::~FileLock() = default;
#endif
