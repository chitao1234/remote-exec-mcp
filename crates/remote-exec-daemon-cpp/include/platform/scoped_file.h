#pragma once
#include "platform/platform_macro.h"

#include <cstdint>
#include <cstdio>
#include <limits>

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <sys/types.h>

#include "remote_exec_cpp_config.h"
#endif

// Match the offset type of the stdio seek API used by the replay log.
#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) && REMOTE_EXEC_CPP_HAVE_FSEEKO
using FileOffset = off_t;
#else
using FileOffset = long;
#endif

constexpr std::uint64_t MAX_FILE_OFFSET = std::numeric_limits<FileOffset>::max();

class ScopedFile {
public:
    ScopedFile() : file_(nullptr) {}
    explicit ScopedFile(FILE* file) : file_(file) {}

    ~ScopedFile() { reset(); }

    ScopedFile(ScopedFile&& other) noexcept : file_(other.release()) {}

    ScopedFile& operator=(ScopedFile&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    ScopedFile(const ScopedFile&) = delete;
    ScopedFile& operator=(const ScopedFile&) = delete;

    FILE* get() const { return file_; }

    bool valid() const { return file_ != nullptr; }

    FILE* release() {
        FILE* file = file_;
        file_ = nullptr;
        return file;
    }

    int close() {
        if (file_ == nullptr) {
            return 0;
        }
        FILE* file = file_;
        file_ = nullptr;
        return std::fclose(file);
    }

    void reset(FILE* file = nullptr) {
        if (file_ != nullptr) {
            std::fclose(file_);
        }
        file_ = file;
    }

private:
    FILE* file_;
};
