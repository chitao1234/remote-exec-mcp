#include "core/state_lock.h"

#ifndef REMOTE_EXEC_CPP_NO_FILE_LOCKS

#include <stdexcept>

#include "platform/platform.h"
#include "platform/posix_fd.h"

#if REMOTE_EXEC_CPP_HAVE_FLOCK                                                                     \
    && !(REMOTE_EXEC_CPP_PREFER_FCNTL_LOCKS && REMOTE_EXEC_CPP_HAVE_FCNTL_LOCKS)
#define REMOTE_EXEC_CPP_USE_FLOCK 1
#include <sys/file.h>
#else
#include <algorithm>
#include <condition_variable>
#include <list>
#include <mutex>
#endif

namespace {

#ifdef REMOTE_EXEC_CPP_USE_FLOCK
int acquire_lock(const std::string& path, bool wait, bool* opened) {
    posix_fd::UniqueFd file(posix_fd::open_cloexec_path(path.c_str(), O_CREAT | O_RDWR, 0600));
    if (!file.valid())
        return -1;
    *opened = true;
    if (posix_eintr::retry<int>([&]() { return flock(file.get(), LOCK_EX | (wait ? 0 : LOCK_NB)); })
        != 0) {
        const int error = errno;
        file.reset();
        errno = error;
        return -1;
    }
    return file.release();
}

void release_lock(int fd) {
    if (fd >= 0) {
        (void)flock(fd, LOCK_UN);
        posix_fd::close_ignoring_errors(fd);
    }
}
#else
struct RecordLock {
    struct stat identity;
    std::list<posix_fd::UniqueFd> files;
};

// A traditional fcntl lock is process-wide. Closing any descriptor for its
// inode drops it, so serialize acquisitions by inode and retain any descriptor
// opened in a path replacement race until its owner releases the lock.
class RecordLocks {
public:
    int acquire(const std::string& path, bool wait, bool* opened) {
        std::list<RecordLock> pending(1);
        pending.front().files.emplace_back();
        std::unique_lock<std::mutex> guard(mutex_);
        for (;;) {
            struct stat identity;
            if (posix_eintr::retry<int>([&]() { return stat(path.c_str(), &identity); }) == 0
                && find(identity) != locks_.end()) {
                *opened = true;
                if (!wait) {
                    errno = EAGAIN;
                    return -1;
                }
                released_.wait(guard);
                continue;
            }

            auto& file = pending.front().files.front();
            file.reset(posix_fd::open_cloexec_path(path.c_str(), O_CREAT | O_RDWR, 0600));
            if (!file.valid())
                return -1;
            const int fd = file.get();
            if (posix_eintr::retry<int>([&]() { return fstat(fd, &identity); }) != 0) {
                const int error = errno;
                file.reset();
                errno = error;
                return -1;
            }
            *opened = true;
            const auto existing = find(identity);
            if (existing != locks_.end()) {
                existing->files.splice(existing->files.end(), pending.front().files);
                if (!wait) {
                    errno = EAGAIN;
                    return -1;
                }
                pending.front().files.emplace_back();
                released_.wait(guard);
                continue;
            }

            pending.front().identity = identity;
            locks_.splice(locks_.end(), pending);
            guard.unlock();
            struct flock request = {};
            request.l_type = F_WRLCK;
            request.l_whence = SEEK_SET;
            if (posix_eintr::retry<int>([&]() {
                    return fcntl(fd, wait ? F_SETLKW : F_SETLK, &request);
                })
                == 0) {
                return fd;
            }
            const int error = errno;
            release(fd);
            errno = error;
            return -1;
        }
    }

    void release(int fd) {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto owned = std::find_if(locks_.begin(), locks_.end(), [&](const RecordLock& lock) {
            return lock.files.front().get() == fd;
        });
        locks_.erase(owned);
        released_.notify_all();
    }

private:
    std::list<RecordLock>::iterator find(const struct stat& identity) {
        return std::find_if(locks_.begin(), locks_.end(), [&](const RecordLock& lock) {
            return lock.identity.st_dev == identity.st_dev
                   && lock.identity.st_ino == identity.st_ino;
        });
    }

    std::mutex mutex_;
    std::condition_variable released_;
    std::list<RecordLock> locks_;
};

RecordLocks& record_locks() {
    static RecordLocks locks;
    return locks;
}

int acquire_lock(const std::string& path, bool wait, bool* opened) {
    return record_locks().acquire(path, wait, opened);
}

void release_lock(int fd) {
    if (fd >= 0)
        record_locks().release(fd);
}
#endif

} // namespace

FileLock::FileLock(const std::string& path) {
    bool opened = false;
    fd_ = acquire_lock(path, true, &opened);
    if (fd_ < 0) {
        const int error = errno;
        throw std::runtime_error(
            errno_error::operation_failed(
                (opened ? "lock config " : "open config lock ") + path,
                error
            )
        );
    }
}

FileLock::~FileLock() {
    release_lock(fd_);
}

void StateLock::acquire(const std::string& state_dir, const std::string& path) {
    bool opened = false;
    fd_ = acquire_lock(path, false, &opened);
    if (fd_ < 0) {
        const int error = errno;
        if (opened && (error == EAGAIN || error == EWOULDBLOCK || error == EACCES)) {
            throw std::runtime_error(
                "state directory `" + state_dir + "` is already in use by another process"
            );
        }
        throw std::runtime_error(
            errno_error::operation_failed(
                (opened ? "lock state directory " : "open state lock ") + path,
                error
            )
        );
    }
}

StateLock::~StateLock() {
    release_lock(fd_);
}

#endif
