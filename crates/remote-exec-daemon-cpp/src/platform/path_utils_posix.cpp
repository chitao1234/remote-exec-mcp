#include "path_utils_internal.h"

#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "platform/platform.h"
#include "platform/posix_eintr.h"

namespace path_utils {

namespace {

const std::size_t MAX_SYMLINK_TARGET_BYTES = 1024U * 1024U;

class ScopedDirHandle {
public:
    explicit ScopedDirHandle(DIR* dir) : dir_(dir) {}

    ~ScopedDirHandle() {
        if (dir_ != nullptr) {
            const int saved_errno = errno;
            closedir(dir_);
            errno = saved_errno;
        }
    }

    DIR* get() const { return dir_; }

private:
    DIR* dir_;
};

void fill_metadata_from_stat(PathMetadata* metadata, const struct stat& st) {
    *metadata = PathMetadata();
    metadata->exists = true;
    metadata->is_regular_file = S_ISREG(st.st_mode);
    metadata->is_directory = S_ISDIR(st.st_mode);
    metadata->is_symlink = S_ISLNK(st.st_mode);
    metadata->size = st.st_size < 0 ? 0U : static_cast<std::uint64_t>(st.st_size);
    metadata->mode_bits = static_cast<unsigned int>(st.st_mode & 07777U);
    metadata->has_mode_bits = true;
}

} // namespace

bool parse_absolute_path_prefix(const std::string& path, AbsolutePathPrefix* prefix) {
    if (prefix == nullptr) {
        return false;
    }
    prefix->value.clear();
    prefix->start = 0;

    if (path.empty() || path[0] != '/')
        return false;
    prefix->value = "/";
    prefix->start = 1U;
    return true;
}

void make_directory_if_missing(const std::string& path) {
    if (path.empty()) {
        return;
    }
    if (posix_eintr::retry<int>([&]() { return mkdir(path.c_str(), 0777); }) != 0
        && errno != EEXIST) {
        const int code = errno;
        throw std::runtime_error(
            errno_error::operation_failed("mkdir `" + path + "`", code) + " (errno "
            + std::to_string(code) + ")"
        );
    }
}

bool create_directory_exclusive(const std::string& path) {
    return posix_eintr::retry<int>([&]() { return ::mkdir(path.c_str(), 0700); }) == 0;
}

FILE* open_file(const std::string& path, const char* mode) {
    return posix_eintr::retry_null<FILE*>([&]() { return std::fopen(path.c_str(), mode); });
}

FILE* open_file_exclusive(const std::string& path) {
    const int fd = posix_eintr::retry<int>([&]() {
        return ::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    });
    if (fd < 0)
        return nullptr;
    FILE* file = fdopen(fd, "w+b");
    if (!file) {
        const int error = errno;
        ::close(fd);
        remove_path(path);
        errno = error;
    }
    return file;
}

bool path_metadata(const std::string& path, PathMetadata* metadata) {
    struct stat st;
    if (posix_eintr::retry<int>([&]() { return stat(path.c_str(), &st); }) != 0) {
        return false;
    }
    fill_metadata_from_stat(metadata, st);
    return true;
}

bool path_metadata_no_follow(const std::string& path, PathMetadata* metadata) {
    struct stat st;
    if (posix_eintr::retry<int>([&]() { return lstat(path.c_str(), &st); }) != 0) {
        return false;
    }
    fill_metadata_from_stat(metadata, st);
    return true;
}

bool modified_time_ms(const std::string& path, std::uint64_t* time) {
    struct stat st;
    if (posix_eintr::retry<int>([&]() { return stat(path.c_str(), &st); }) != 0)
        return false;
    *time = st.st_mtime > 0 ? static_cast<std::uint64_t>(st.st_mtime) * 1000U : 0U;
    return true;
}

bool file_identity(const std::string& path, FileIdentity* identity) {
    if (identity == nullptr) {
        errno = EINVAL;
        return false;
    }
    *identity = FileIdentity();
    struct stat st;
    if (posix_eintr::retry<int>([&]() { return stat(path.c_str(), &st); }) != 0) {
        return false;
    }
    identity->valid = true;
    identity->device = static_cast<unsigned long long>(st.st_dev);
    identity->file = static_cast<unsigned long long>(st.st_ino);
    return true;
}

bool remove_path(const std::string& path) {
    int result;
    result = posix_eintr::retry<int>([&]() { return std::remove(path.c_str()); });
    if (result == 0)
        return true;

    const int remove_error = errno;
    PathMetadata metadata;
    if (!path_metadata_no_follow(path, &metadata))
        return false;

    // Some Windows CRTs report ENOENT when a file-removal call is given a
    // directory path. Preserve the cleanup failure if the entry still exists.
    errno = remove_error == ENOENT ? EACCES : remove_error;
    return false;
}

bool file_identity_no_follow(const std::string& path, FileIdentity* identity) {
    if (identity == nullptr) {
        errno = EINVAL;
        return false;
    }
    *identity = FileIdentity();
    struct stat st;
    if (posix_eintr::retry<int>([&]() { return lstat(path.c_str(), &st); }) != 0)
        return false;
    identity->valid = true;
    identity->device = static_cast<unsigned long long>(st.st_dev);
    identity->file = static_cast<unsigned long long>(st.st_ino);
    return true;
}

bool native_entry_name(const std::string& path, std::string* name) {
    (void)path;
    (void)name;
    return false;
}

bool remove_directory(const std::string& path) {
    return posix_eintr::retry<int>([&]() { return rmdir(path.c_str()); }) == 0;
}

bool rename_path(const std::string& source, const std::string& destination) {
    return posix_eintr::retry<int>([&]() {
               return std::rename(source.c_str(), destination.c_str());
           })
           == 0;
}

bool set_path_mode(const std::string& path, unsigned int mode) {
    return posix_eintr::retry<int>([&]() { return chmod(path.c_str(), static_cast<mode_t>(mode)); })
           == 0;
}

bool add_executable_bits(FILE* file) {
    if (file == nullptr) {
        errno = EINVAL;
        return false;
    }
    const int fd = fileno(file);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (posix_eintr::retry<int>([&]() { return fstat(fd, &st); }) != 0) {
        return false;
    }
    return posix_eintr::retry<int>([&]() { return fchmod(fd, st.st_mode | 0111); }) == 0;
}

bool read_symlink_target(const std::string& path, std::string* target) {
    if (target == nullptr) {
        errno = EINVAL;
        return false;
    }
    std::size_t capacity = 4096U;
    while (capacity <= MAX_SYMLINK_TARGET_BYTES) {
        std::vector<char> buffer(capacity);
        const ssize_t target_len = posix_eintr::retry<ssize_t>([&]() {
            return readlink(path.c_str(), buffer.data(), buffer.size());
        });
        if (target_len < 0) {
            return false;
        }
        if (static_cast<std::size_t>(target_len) < buffer.size()) {
            target->assign(buffer.data(), static_cast<std::size_t>(target_len));
            return true;
        }
        if (capacity > MAX_SYMLINK_TARGET_BYTES / 2U) {
            break;
        }
        capacity *= 2U;
    }
    errno = ENAMETOOLONG;
    return false;
}

bool create_symlink(const std::string& target, const std::string& path) {
    return posix_eintr::retry<int>([&]() { return symlink(target.c_str(), path.c_str()); }) == 0;
}

std::vector<DirectoryEntryInfo> read_directory_entries(
    const std::string& path,
    const std::function<void(const std::string&)>& before_append,
    bool skip_missing
) {
    std::vector<DirectoryEntryInfo> entries;
    ScopedDirHandle dir(posix_eintr::retry_null<DIR*>([&]() { return opendir(path.c_str()); }));
    if (dir.get() == nullptr) {
        const int code = errno;
        throw std::runtime_error(
            errno_error::operation_failed("opendir `" + path + "`", code) + " (errno "
            + std::to_string(code) + ")"
        );
    }

    dirent* entry = nullptr;
    errno = 0;
    while ((entry = posix_eintr::retry_null<dirent*>([&]() {
                errno = 0;
                return readdir(dir.get());
            }))
           != nullptr) {
        const std::string name(entry->d_name);
        if (name == "." || name == "..") {
            continue;
        }
        if (before_append)
            before_append(name);
        const std::string child = join_path(path, name);
        PathMetadata metadata;
        if (!path_metadata_no_follow(child, &metadata)) {
            if (skip_missing && errno == ENOENT)
                continue;
            const int code = errno;
            throw std::runtime_error(
                errno_error::operation_failed("lstat `" + child + "`", code) + " (errno "
                + std::to_string(code) + ")"
            );
        }
        entries.push_back(
            DirectoryEntryInfo{
                name,
                metadata.is_directory,
                metadata.is_regular_file,
                metadata.is_symlink
            }
        );
        errno = 0;
    }
    if (errno != 0) {
        const int code = errno;
        throw std::runtime_error(
            errno_error::operation_failed("readdir `" + path + "`", code) + " (errno "
            + std::to_string(code) + ")"
        );
    }
    sort_directory_entries(entries);
    return entries;
}

} // namespace path_utils
