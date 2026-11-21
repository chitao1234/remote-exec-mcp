#include "core/state_lock.h"

#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <unistd.h>

FileLock::FileLock(const std::string& path) {
    fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd_ < 0) {
        throw std::runtime_error("unable to open config lock " + path);
    }
    if (flock(fd_, LOCK_EX) != 0) {
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error("unable to lock config " + path);
    }
}

FileLock::~FileLock() {
    if (fd_ >= 0) {
        (void)flock(fd_, LOCK_UN);
        ::close(fd_);
    }
}

void StateLock::acquire(const std::string& state_dir, const std::string& path) {
    fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd_ < 0) {
        throw std::runtime_error("unable to open state lock " + path);
    }
    if (flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error(
            "state directory `" + state_dir + "` is already in use by another process"
        );
    }
}

StateLock::~StateLock() {
    if (fd_ >= 0) {
        (void)flock(fd_, LOCK_UN);
        ::close(fd_);
    }
}
