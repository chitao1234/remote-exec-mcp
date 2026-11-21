#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include "platform/win32_error.h"
#include "platform/win32_native_string.h"
#include <direct.h>
#include <windows.h>
#else
#include <cerrno>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utime.h>

#endif
#include "platform/platform.h"
#include "platform/scoped_file.h"

namespace test_fs {

class path {
public:
    path() {}
    path(const char* value) : value_(value == NULL ? "" : value) {}
    path(const std::string& value) : value_(value) {}

    std::string string() const { return value_; }

    const char* c_str() const { return value_.c_str(); }

    path parent_path() const {
        const std::string::size_type slash = value_.find_last_of("/\\");
        if (slash == std::string::npos) {
            return path();
        }
        if (slash == 0U) {
            return path(value_.substr(0, 1U));
        }
        return path(value_.substr(0, slash));
    }

    path filename() const {
        const std::string::size_type slash = value_.find_last_of("/\\");
        if (slash == std::string::npos) {
            return path(value_);
        }
        return path(value_.substr(slash + 1U));
    }

private:
    std::string value_;
};

inline bool operator==(const path& left, const path& right) {
    return left.string() == right.string();
}

inline bool operator!=(const path& left, const path& right) {
    return !(left == right);
}

inline path operator/(const path& base, const std::string& child) {
    std::string joined = base.string();
    if (!joined.empty() && joined[joined.size() - 1] != '/' && joined[joined.size() - 1] != '\\') {
#ifdef _WIN32
        joined.push_back('\\');
#else
        joined.push_back('/');
#endif
    }
    joined += child;
    return path(joined);
}

inline path operator/(const path& base, const char* child) {
    return base / std::string(child == NULL ? "" : child);
}

inline path operator/(const path& base, const path& child) {
    return base / child.string();
}

#ifdef _WIN32
inline remote_exec_win32::NativeString native_from_utf8(const std::string& value) {
    try {
        return remote_exec_win32::native_from_utf8(value, "test filesystem");
    } catch (const std::exception&) {
        throw std::runtime_error("unable to convert UTF-8 path");
    }
}

inline std::string utf8_from_native(const remote_exec_win32::NativeString& value) {
    try {
        return remote_exec_win32::utf8_from_native(value, "test filesystem");
    } catch (const std::exception&) {
        throw std::runtime_error("unable to convert native path to UTF-8");
    }
}
#endif

inline FILE* open_file(const path& target, const char* mode) {
#ifdef _WIN32
    const remote_exec_win32::NativeString native = native_from_utf8(target.string());
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    return std::fopen(native.c_str(), mode);
#else
    const remote_exec_win32::NativeString native_mode = remote_exec_win32::native_from_ascii(mode);
    return _wfopen(native.c_str(), native_mode.c_str());
#endif
#else
    return std::fopen(target.c_str(), mode);
#endif
}

inline std::string read_file_bytes(const path& target) {
    ScopedFile file(open_file(target, "rb"));
    if (!file.valid()) {
        throw std::runtime_error("unable to open file " + target.string());
    }

    std::string contents;
    char buffer[4096];
    while (true) {
        const std::size_t received = std::fread(buffer, 1, sizeof(buffer), file.get());
        if (received > 0U) {
            contents.append(buffer, received);
        }
        if (received < sizeof(buffer)) {
            if (std::ferror(file.get()) != 0) {
                throw std::runtime_error("unable to read file " + target.string());
            }
            break;
        }
    }
    return contents;
}

inline void write_file_bytes(const path& target, const std::string& contents) {
    ScopedFile file(open_file(target, "wb"));
    if (!file.valid()) {
        throw std::runtime_error("unable to open file " + target.string());
    }
    if (!contents.empty()
        && std::fwrite(contents.data(), 1, contents.size(), file.get()) != contents.size()) {
        throw std::runtime_error("unable to write file " + target.string());
    }
    if (file.close() != 0) {
        throw std::runtime_error("unable to write file " + target.string());
    }
}

enum class perms : unsigned {
    none = 0U,
    owner_exec = 0100U,
    group_exec = 0010U,
    others_exec = 0001U,
    owner_all = 0700U,
};

inline perms operator|(perms left, perms right) {
    return static_cast<perms>(static_cast<unsigned>(left) | static_cast<unsigned>(right));
}

enum class perm_options {
    replace,
    add,
};

class file_status {
public:
    explicit file_status(perms mode) : mode_(mode) {}

    perms permissions() const { return mode_; }

private:
    perms mode_;
};

#ifdef _WIN32

inline path temp_directory_path() {
    const char* temp = std::getenv("TEMP");
    if (temp == NULL || temp[0] == '\0') {
        temp = std::getenv("TMP");
    }
    if (temp == NULL || temp[0] == '\0') {
        return path(".");
    }
    return path(temp);
}

inline unsigned long current_process_id() {
    return static_cast<unsigned long>(GetCurrentProcessId());
}

inline bool exists(const path& target) {
    const remote_exec_win32::NativeString native = native_from_utf8(target.string());
    return remote_exec_win32::get_file_attributes_native(native.c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline bool is_directory(const path& target) {
    const remote_exec_win32::NativeString native = native_from_utf8(target.string());
    const DWORD attributes = remote_exec_win32::get_file_attributes_native(native.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

inline void throw_last_error(const std::string& operation, const path& target) {
    throw std::runtime_error(
        operation + " failed for `" + target.string()
        + "`: " + error_message_from_code(operation.c_str(), GetLastError())
    );
}

inline void set_modified_time_seconds_ago(const path& target, unsigned long seconds_ago) {
    const remote_exec_win32::NativeString native = native_from_utf8(target.string());
    HANDLE file = remote_exec_win32::create_file_native(
        native.c_str(),
        FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (file == INVALID_HANDLE_VALUE)
        throw_last_error("CreateFile", target);

    SYSTEMTIME system;
    GetSystemTime(&system);
    FILETIME current;
    if (!SystemTimeToFileTime(&system, &current)) {
        const DWORD error = GetLastError();
        CloseHandle(file);
        throw std::runtime_error(
            "SystemTimeToFileTime failed: " + error_message_from_code("SystemTimeToFileTime", error)
        );
    }
    ULARGE_INTEGER ticks;
    ticks.LowPart = current.dwLowDateTime;
    ticks.HighPart = current.dwHighDateTime;
    ticks.QuadPart -= static_cast<unsigned long long>(seconds_ago) * 10000000ULL;
    FILETIME modified;
    modified.dwLowDateTime = ticks.LowPart;
    modified.dwHighDateTime = ticks.HighPart;
    if (!SetFileTime(file, NULL, NULL, &modified)) {
        const DWORD error = GetLastError();
        CloseHandle(file);
        throw std::runtime_error(
            "SetFileTime failed: " + error_message_from_code("SetFileTime", error)
        );
    }
    CloseHandle(file);
}

inline void create_directory_if_missing(const path& target) {
    if (target.string().empty() || exists(target)) {
        return;
    }
    const remote_exec_win32::NativeString native = native_from_utf8(target.string());
    if (!remote_exec_win32::create_directory_native(native.c_str())
        && GetLastError() != ERROR_ALREADY_EXISTS) {
        throw_last_error(remote_exec_win32::native_api_name("CreateDirectory"), target);
    }
}

inline void create_directories(const path& target) {
    const std::string text = target.string();
    if (text.empty() || exists(target)) {
        return;
    }

    std::size_t start = 0;
    if (text.size() >= 2 && text[1] == ':') {
        start = 2;
    }
    while (start < text.size() && (text[start] == '/' || text[start] == '\\')) {
        ++start;
    }

    for (std::size_t index = start; index <= text.size(); ++index) {
        if (index != text.size() && text[index] != '/' && text[index] != '\\') {
            continue;
        }
        const std::string prefix = text.substr(0, index);
        if (!prefix.empty() && !(prefix.size() == 2 && prefix[1] == ':')) {
            create_directory_if_missing(path(prefix));
        }
    }
}

inline void remove_all(const path& target) {
    const remote_exec_win32::NativeString native = native_from_utf8(target.string());
    const DWORD attributes = remote_exec_win32::get_file_attributes_native(native.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        return;
    }

    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (!remote_exec_win32::delete_file_native(native.c_str())) {
            throw_last_error(remote_exec_win32::native_api_name("DeleteFile"), target);
        }
        return;
    }

    const path search = target / "*";
    remote_exec_win32::NativeFindData data;
    const remote_exec_win32::NativeString native_search = native_from_utf8(search.string());
    HANDLE handle = remote_exec_win32::find_first_file_native(native_search.c_str(), &data);
    if (handle != INVALID_HANDLE_VALUE) {
        do {
            const std::string name =
                remote_exec_win32::utf8_from_native(data.cFileName, "FindFirstFile");
            if (name == "." || name == "..") {
                continue;
            }
            remove_all(target / name);
        } while (remote_exec_win32::find_next_file_native(handle, &data));
        FindClose(handle);
    }

    if (!remote_exec_win32::remove_directory_native(native.c_str())) {
        throw_last_error(remote_exec_win32::native_api_name("RemoveDirectory"), target);
    }
}

#else

inline void throw_errno(const std::string& operation, const path& target, int error) {
    throw std::runtime_error(
        operation + " failed for `" + target.string()
        + "`: " + errno_error::message_from_errno(error)
    );
}

inline void set_modified_time_seconds_ago(const path& target, unsigned long seconds_ago) {
    const std::time_t modified = std::time(NULL) - static_cast<std::time_t>(seconds_ago);
    struct utimbuf times;
    times.actime = modified;
    times.modtime = modified;
    if (::utime(target.c_str(), &times) != 0)
        throw_errno("utime", target, errno);
}

inline path temp_directory_path() {
    const char* temp = std::getenv("TMPDIR");
    if (temp == NULL || temp[0] == '\0') {
        temp = "/tmp";
    }
    return path(temp);
}

inline unsigned long current_process_id() {
    return static_cast<unsigned long>(getpid());
}

inline bool exists(const path& target) {
    struct stat info;
    return ::stat(target.c_str(), &info) == 0;
}

inline bool is_directory(const path& target) {
    struct stat info;
    return ::stat(target.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

inline void create_directory_if_missing(const path& target) {
    if (target.string().empty() || exists(target)) {
        return;
    }
    if (::mkdir(target.c_str(), 0777) != 0 && errno != EEXIST) {
        throw_errno("mkdir", target, errno);
    }
}

inline void create_directories(const path& target) {
    const std::string text = target.string();
    if (text.empty() || exists(target)) {
        return;
    }

    std::size_t start = 0;
    while (start < text.size() && text[start] == '/') {
        ++start;
    }

    for (std::size_t index = start; index <= text.size(); ++index) {
        if (index != text.size() && text[index] != '/') {
            continue;
        }
        const std::string prefix = text.substr(0, index);
        if (!prefix.empty()) {
            create_directory_if_missing(path(prefix));
        }
    }
}

inline void remove_all(const path& target) {
    struct stat info;
    if (::lstat(target.c_str(), &info) != 0) {
        if (errno == ENOENT) {
            return;
        }
        throw_errno("lstat", target, errno);
    }

    if (!S_ISDIR(info.st_mode) || S_ISLNK(info.st_mode)) {
        if (::unlink(target.c_str()) != 0) {
            throw_errno("unlink", target, errno);
        }
        return;
    }

    DIR* dir = ::opendir(target.c_str());
    if (dir == NULL) {
        throw_errno("opendir", target, errno);
    }

    for (;;) {
        errno = 0;
        dirent* entry = ::readdir(dir);
        if (entry == NULL) {
            if (errno != 0) {
                const int error = errno;
                ::closedir(dir);
                throw_errno("readdir", target, error);
            }
            break;
        }

        const std::string name(entry->d_name);
        if (name == "." || name == "..") {
            continue;
        }
        remove_all(target / name);
    }

    if (::closedir(dir) != 0) {
        throw_errno("closedir", target, errno);
    }
    if (::rmdir(target.c_str()) != 0) {
        throw_errno("rmdir", target, errno);
    }
}

inline void create_symlink(const path& target, const path& link) {
    if (::symlink(target.c_str(), link.c_str()) != 0) {
        throw_errno("symlink", link, errno);
    }
}

inline path read_symlink(const path& link) {
    std::vector<char> buffer(256U);
    for (;;) {
        const ssize_t length = ::readlink(link.c_str(), &buffer[0], buffer.size());
        if (length < 0) {
            throw_errno("readlink", link, errno);
        }
        if (static_cast<std::size_t>(length) < buffer.size()) {
            return path(std::string(&buffer[0], static_cast<std::size_t>(length)));
        }
        buffer.resize(buffer.size() * 2U);
    }
}

inline file_status status(const path& target) {
    struct stat info;
    if (::stat(target.c_str(), &info) != 0) {
        throw_errno("stat", target, errno);
    }
    return file_status(static_cast<perms>(static_cast<unsigned>(info.st_mode) & 07777U));
}

inline void permissions(const path& target, perms mode, perm_options options) {
    unsigned next_mode = static_cast<unsigned>(mode);
    if (options == perm_options::add) {
        next_mode |= static_cast<unsigned>(status(target).permissions());
    }
    if (::chmod(target.c_str(), static_cast<mode_t>(next_mode)) != 0) {
        throw_errno("chmod", target, errno);
    }
}

class directory_entry {
public:
    directory_entry() {}
    explicit directory_entry(const test_fs::path& value) : path_(value) {}

    const test_fs::path& path() const { return path_; }

private:
    test_fs::path path_;
};

class directory_iterator {
public:
    directory_iterator() : dir_(NULL) {}

    explicit directory_iterator(const test_fs::path& root) : dir_(NULL), root_(root) {
        dir_ = ::opendir(root.c_str());
        if (dir_ == NULL) {
            throw_errno("opendir", root, errno);
        }
        advance();
    }

    ~directory_iterator() {
        if (dir_ != NULL) {
            ::closedir(dir_);
        }
    }

    const directory_entry& operator*() const { return current_; }

    const directory_entry* operator->() const { return &current_; }

    directory_iterator& operator++() {
        advance();
        return *this;
    }

    bool operator==(const directory_iterator& other) const {
        return dir_ == NULL && other.dir_ == NULL;
    }

    bool operator!=(const directory_iterator& other) const { return !(*this == other); }

private:
    directory_iterator(const directory_iterator&);
    directory_iterator& operator=(const directory_iterator&);

    void advance() {
        if (dir_ == NULL) {
            return;
        }

        for (;;) {
            errno = 0;
            dirent* entry = ::readdir(dir_);
            if (entry == NULL) {
                if (errno != 0) {
                    throw_errno("readdir", root_, errno);
                }
                ::closedir(dir_);
                dir_ = NULL;
                current_ = directory_entry();
                return;
            }

            const std::string name(entry->d_name);
            if (name == "." || name == "..") {
                continue;
            }
            current_ = directory_entry(root_ / name);
            return;
        }
    }

    DIR* dir_;
    test_fs::path root_;
    directory_entry current_;
};

#endif

#ifndef _WIN32
inline std::vector<path> files_with_extension(const path& root, const std::string& extension) {
    std::vector<path> pending(1U, root);
    std::vector<path> found;
    while (!pending.empty()) {
        const path dir = pending.back();
        pending.pop_back();
        for (directory_iterator it(dir), end; it != end; ++it) {
            const auto file = it->path();
            if (is_directory(file)) {
                pending.push_back(file);
            } else {
                auto name = file.filename().string();
                for (char& byte : name) {
                    if (byte >= 'A' && byte <= 'Z')
                        byte = static_cast<char>(byte - 'A' + 'a');
                }
                if (name.size() >= extension.size()
                    && name.compare(name.size() - extension.size(), extension.size(), extension)
                           == 0)
                    found.push_back(file);
            }
        }
    }
    return found;
}

// Hold physical cleanup on a file after its public release waiter disappears.
// A renamed backing file keeps existing I/O valid while a nonempty directory
// at the original pathname makes file removal fail. Unwinding restores it.
class FileCleanupFault {
public:
    explicit FileCleanupFault(const path& target)
        : target_(target), saved_(target.string() + ".saved") {
        if (std::rename(target_.c_str(), saved_.c_str()) != 0)
            throw_errno("rename cleanup backing", target_, errno);
        create_directories(target_);
        write_file_bytes(target_ / "blocker", "keep");
    }
    ~FileCleanupFault() {
        try {
            restore();
        } catch (...) {
        }
    }
    void restore() {
        if (saved_.string().empty())
            return;
        remove_all(target_);
        if (std::rename(saved_.c_str(), target_.c_str()) != 0)
            throw_errno("restore cleanup backing", target_, errno);
        saved_ = path();
    }

private:
    FileCleanupFault(const FileCleanupFault&);
    FileCleanupFault& operator=(const FileCleanupFault&);
    path target_;
    path saved_;
};
#endif

inline path unique_test_root(const std::string& name) {
    static std::atomic<unsigned long> sequence(0UL);
    const path temporary = temp_directory_path();
#ifdef _WIN32
    const unsigned long process = current_process_id();
    for (unsigned long attempt = 0U; attempt < 4096U; ++attempt) {
        const unsigned long serial = sequence.fetch_add(1UL, std::memory_order_relaxed);
        std::uint32_t hash = 2166136261U;
        const auto mix = [&hash](unsigned char value) { hash = (hash ^ value) * 16777619U; };
        for (const unsigned char value : name)
            mix(value);
        for (unsigned shift = 0U; shift < sizeof(process) * 8U; shift += 8U)
            mix(static_cast<unsigned char>(process >> shift));
        for (unsigned shift = 0U; shift < sizeof(serial) * 8U; shift += 8U)
            mix(static_cast<unsigned char>(serial >> shift));
        char component[9];
        std::snprintf(component, sizeof(component), "T%07lX", hash & 0x0fffffffUL);
        const path candidate = temporary / component;
        const remote_exec_win32::NativeString native = native_from_utf8(candidate.string());
        if (remote_exec_win32::create_directory_native(native.c_str())) {
            return candidate;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            throw_last_error(remote_exec_win32::native_api_name("CreateDirectory"), candidate);
        }
    }
    throw std::runtime_error("unable to allocate a unique short test directory");
#else
    const std::string prefix = name + "-" + std::to_string(current_process_id()) + "-";
    // Claim the directory atomically. PIDs can be reused between test runs,
    // and the same test may need multiple roots within one process.
    for (;;) {
        const path candidate =
            temporary
            / (prefix + std::to_string(sequence.fetch_add(1UL, std::memory_order_relaxed)));
#ifdef _WIN32
        const remote_exec_win32::NativeString native = native_from_utf8(candidate.string());
        if (remote_exec_win32::create_directory_native(native.c_str())) {
            return candidate;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            throw_last_error(remote_exec_win32::native_api_name("CreateDirectory"), candidate);
        }
#else
        if (::mkdir(candidate.c_str(), 0700) == 0) {
            return candidate;
        }
        if (errno != EEXIST) {
            throw_errno("mkdir", candidate, errno);
        }
#endif
    }
#endif
}

} // namespace test_fs
