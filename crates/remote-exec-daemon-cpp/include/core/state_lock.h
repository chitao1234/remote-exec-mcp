#pragma once

#include <string>

#include "core/config.h"

// Process-lifetime exclusive lock for a daemon state directory. The OS releases
// the lock automatically if the process exits or crashes.
class StateLock {
public:
    explicit StateLock(const std::string& state_dir, const std::string& lock_name = "state.lck");
    ~StateLock();

    StateLock(const StateLock&) = delete;
    StateLock& operator=(const StateLock&) = delete;

private:
    void acquire(const std::string& state_dir, const std::string& path);

#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int fd_ = -1;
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
#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

std::string generate_uuid();

// State directory derived from explicit config or the stable daemon id.
std::string daemon_state_dir(const DaemonConfig& config);

// Platform state root, or an empty string when no home directory is available.
std::string platform_state_root();
