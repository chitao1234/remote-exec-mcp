#pragma once
#include "platform/platform_macro.h"

#include <string>

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include "remote_exec_cpp_config.h"
#endif

constexpr bool file_locks_enabled() {
#ifdef REMOTE_EXEC_CPP_NO_FILE_LOCKS
    return false;
#else
    return true;
#endif
}

// Process-lifetime exclusive lock for a daemon state directory. The OS releases
// the lock automatically if the process exits or crashes.
class StateLock {
public:
    explicit StateLock(const std::string& state_dir, const std::string& lock_name = "state.lck");
    ~StateLock();

    StateLock(const StateLock&) = delete;
    StateLock& operator=(const StateLock&) = delete;

private:
#ifndef REMOTE_EXEC_CPP_NO_FILE_LOCKS
    void acquire(const std::string& state_dir, const std::string& path);

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    void* handle_ = nullptr;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    int fd_ = -1;
#endif
#endif
};

// Short-lived exclusive lock used while generating and writing a config id.
class FileLock {
public:
    explicit FileLock(const std::string& path);
    ~FileLock();

    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
#ifndef REMOTE_EXEC_CPP_NO_FILE_LOCKS
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    void* handle_ = nullptr;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    int fd_ = -1;
#endif
#endif
};
