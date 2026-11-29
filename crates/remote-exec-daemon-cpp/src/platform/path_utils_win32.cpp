#include "path_utils_internal.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <stdexcept>
#include <sys/stat.h>
#include <windows.h>

#include "platform/platform.h"
#include "platform/win32_error.h"
#include "platform/win32_native_string.h"

namespace path_utils {

namespace {

const unsigned int RENAME_RETRY_ATTEMPTS = 8U;
const unsigned long RENAME_RETRY_MAX_DELAY_MS = 16UL;

int last_error_to_errno(DWORD error) {
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_DIRECTORY:
        return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return EACCES;
    default:
        return EIO;
    }
}

bool should_retry_rename_error(DWORD error) {
    return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION
           || error == ERROR_LOCK_VIOLATION || error == ERROR_ALREADY_EXISTS
           || error == ERROR_FILE_EXISTS;
}

#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
BOOL move_file_replace_ansi(const char* source, const char* destination) {
    if (MoveFileA(source, destination) != 0) {
        return TRUE;
    }

    const DWORD move_error = GetLastError();
    if (move_error != ERROR_ALREADY_EXISTS && move_error != ERROR_FILE_EXISTS) {
        SetLastError(move_error);
        return FALSE;
    }

    if (DeleteFileA(destination) == 0) {
        const DWORD delete_error = GetLastError();
        if (delete_error != ERROR_FILE_NOT_FOUND && delete_error != ERROR_PATH_NOT_FOUND) {
            SetLastError(delete_error);
            return FALSE;
        }
    }

    return MoveFileA(source, destination);
}
#endif

bool is_windows_separator(remote_exec_win32::NativeChar ch) {
    return ch == remote_exec_win32::native_char('\\') || ch == remote_exec_win32::native_char('/');
}

bool has_find_wildcard(const remote_exec_win32::NativeString& path) {
    std::size_t start = 0U;
    if (path.size() >= 4U && is_windows_separator(path[0]) && is_windows_separator(path[1])
        && (path[2] == remote_exec_win32::native_char('?')
            || path[2] == remote_exec_win32::native_char('.'))
        && is_windows_separator(path[3])) {
        start = 4U;
    }

    for (std::size_t i = start; i < path.size(); ++i) {
        if (path[i] == remote_exec_win32::native_char('*')
            || path[i] == remote_exec_win32::native_char('?')) {
            return true;
        }
    }
    return false;
}

void fill_metadata_from_win32_attributes(
    PathMetadata* metadata,
    DWORD attributes,
    DWORD file_size_high,
    DWORD file_size_low
) {
    *metadata = PathMetadata();
    metadata->exists = true;
    metadata->is_symlink = (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    metadata->is_directory = !metadata->is_symlink && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    metadata->is_regular_file = !metadata->is_directory && !metadata->is_symlink;
    metadata->size = (static_cast<std::uint64_t>(file_size_high) << 32) | file_size_low;
    // Windows attributes are not POSIX permissions. In particular, mapping a
    // directory to 0666 makes it untraversable after import on POSIX. Like the
    // Rust Windows exporter, leave optional mode bits absent on this platform.
}

class ScopedFindHandle {
public:
    explicit ScopedFindHandle(HANDLE handle) : handle_(handle) {}

    ~ScopedFindHandle() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            const int saved_errno = errno;
            const DWORD saved_error = GetLastError();
            FindClose(handle_);
            errno = saved_errno;
            SetLastError(saved_error);
        }
    }

    HANDLE get() const { return handle_; }

    bool valid() const { return handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_;
};

class ScopedKernelHandle {
public:
    explicit ScopedKernelHandle(HANDLE handle) : handle_(handle) {}

    ~ScopedKernelHandle() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            const int saved_errno = errno;
            const DWORD saved_error = GetLastError();
            CloseHandle(handle_);
            errno = saved_errno;
            SetLastError(saved_error);
        }
    }

    HANDLE get() const { return handle_; }

    bool valid() const { return handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_;
};

} // namespace

bool parse_absolute_path_prefix(const std::string& path, AbsolutePathPrefix* prefix) {
    if (prefix == nullptr) {
        return false;
    }
    prefix->value.clear();
    prefix->start = 0;

    if (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':'
        && (path[2] == '\\' || path[2] == '/')) {
        prefix->value = path.substr(0, 2);
        prefix->value.push_back('\\');
        prefix->start = 3;
        return true;
    }
    if (path.size() < 2U || !is_separator(path[0]) || !is_separator(path[1]))
        return false;

    // A UNC server and share form one root. Lexical '..' must not select a
    // different share or turn this into a server-only path.
    std::size_t start = 2U;
    if (path.size() >= 8U && (path[2] == '?' || path[2] == '.') && is_separator(path[3])
        && (path[4] == 'U' || path[4] == 'u') && (path[5] == 'N' || path[5] == 'n')
        && (path[6] == 'C' || path[6] == 'c') && is_separator(path[7]))
        start = 8U;
    const std::size_t server_end = path.find_first_of("\\/", start);
    if (server_end == std::string::npos || server_end == start)
        return false;
    const std::size_t share_start = server_end + 1U;
    const std::size_t share_end = path.find_first_of("\\/", share_start);
    const std::size_t root_end = share_end == std::string::npos ? path.size() : share_end;
    if (root_end == share_start)
        return false;
    prefix->value = path.substr(0U, root_end);
    std::replace(prefix->value.begin(), prefix->value.end(), '/', '\\');
    prefix->value.push_back('\\');
    prefix->start = share_end == std::string::npos ? path.size() : share_end + 1U;
    return true;
}

void make_directory_if_missing(const std::string& path) {
    if (path.empty()) {
        return;
    }
    const remote_exec_win32::NativeString native =
        remote_exec_win32::native_from_utf8(path, "mkdir");
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    if (_mkdir(native.c_str()) != 0 && errno != EEXIST) {
#else
    if (_wmkdir(native.c_str()) != 0 && errno != EEXIST) {
#endif
        const int code = errno;
        throw std::runtime_error(
            errno_error::operation_failed("mkdir `" + path + "`", code) + " (errno "
            + std::to_string(code) + ")"
        );
    }
}

bool create_directory_exclusive(const std::string& path) {
    const auto native = remote_exec_win32::native_from_utf8(path, "CreateDirectory");
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    const BOOL created = CreateDirectoryA(native.c_str(), nullptr);
#else
    const BOOL created = CreateDirectoryW(native.c_str(), nullptr);
#endif
    if (created)
        return true;
    const DWORD error = GetLastError();
    errno = error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS
                ? EEXIST
                : last_error_to_errno(error);
    return false;
}

FILE* open_file(const std::string& path, const char* mode) {
    const remote_exec_win32::NativeString native_path =
        remote_exec_win32::native_from_utf8(path, "fopen");
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    return std::fopen(native_path.c_str(), mode);
#else
    const remote_exec_win32::NativeString native_mode = remote_exec_win32::native_from_ascii(mode);
    return _wfopen(native_path.c_str(), native_mode.c_str());
#endif
}

FILE* open_file_exclusive(const std::string& path) {
    const auto native = remote_exec_win32::native_from_utf8(path, "open exclusive file");
    const int flags = _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_NOINHERIT;
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    const int fd = _open(native.c_str(), flags, _S_IREAD | _S_IWRITE);
#else
    const int fd = _wopen(native.c_str(), flags, _S_IREAD | _S_IWRITE);
#endif
    if (fd < 0)
        return nullptr;
    FILE* file = _fdopen(fd, "w+b");
    if (!file) {
        const int error = errno;
        _close(fd);
        remove_path(path);
        errno = error;
    }
    return file;
}

bool path_metadata(const std::string& path, PathMetadata* metadata) {
    const remote_exec_win32::NativeString native_path =
        remote_exec_win32::native_from_utf8(path, "FindFirstFile");
    if (has_find_wildcard(native_path)) {
        errno = last_error_to_errno(ERROR_INVALID_NAME);
        return false;
    }

    remote_exec_win32::NativeFindData data;
    ScopedFindHandle handle(remote_exec_win32::find_first_file_native(native_path.c_str(), &data));
    if (handle.valid()) {
        fill_metadata_from_win32_attributes(
            metadata,
            data.dwFileAttributes,
            data.nFileSizeHigh,
            data.nFileSizeLow
        );
        return true;
    }

    const DWORD find_error = GetLastError();
    const DWORD attributes = remote_exec_win32::get_file_attributes_native(native_path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        fill_metadata_from_win32_attributes(metadata, attributes, 0U, 0U);
        return true;
    }

    errno = last_error_to_errno(find_error);
    return false;
}

bool path_metadata_no_follow(const std::string& path, PathMetadata* metadata) {
    return path_metadata(path, metadata);
}

bool resolve_followed_path(const std::string& path, std::string* resolved) {
    if (resolved == nullptr) {
        errno = EINVAL;
        return false;
    }
    const remote_exec_win32::NativeString native_path =
        remote_exec_win32::native_from_utf8(path, "resolve destination symlink");
    ScopedKernelHandle file(
        remote_exec_win32::create_file_native(
            native_path.c_str(),
            FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr
        )
    );
    if (!file.valid()) {
        errno = last_error_to_errno(GetLastError());
        return false;
    }

    typedef DWORD(WINAPI * GetFinalPathNameByHandleFn)(
        HANDLE,
        remote_exec_win32::NativeChar*,
        DWORD,
        DWORD
    );
    const HMODULE kernel = GetModuleHandleA("kernel32.dll");
    GetFinalPathNameByHandleFn get_final_path = nullptr;
    if (kernel != nullptr) {
        get_final_path =
            remote_exec_win32::proc_address_as<GetFinalPathNameByHandleFn>(GetProcAddress(
                kernel,
                remote_exec_win32::native_api_name("GetFinalPathNameByHandle").c_str()
            ));
    }
    if (get_final_path == nullptr) {
#ifdef ENOSYS
        errno = ENOSYS;
#else
        errno = EINVAL;
#endif
        return false;
    }

    std::vector<remote_exec_win32::NativeChar> buffer(512U);
    for (;;) {
        const DWORD length = get_final_path(
            file.get(),
            &buffer[0],
            static_cast<DWORD>(buffer.size()),
            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS
        );
        if (length == 0U) {
            const DWORD error = GetLastError();
            errno = last_error_to_errno(error);
            return false;
        }
        if (length < buffer.size()) {
            *resolved = remote_exec_win32::utf8_from_native(
                remote_exec_win32::NativeString(&buffer[0], length),
                "resolve destination symlink"
            );
            return true;
        }
        buffer.resize(static_cast<std::size_t>(length) + 1U);
    }
}

bool modified_time_ms(const std::string& path, std::uint64_t* time) {
    const remote_exec_win32::NativeString native_path =
        remote_exec_win32::native_from_utf8(path, "FindFirstFile");
    if (has_find_wildcard(native_path)) {
        errno = last_error_to_errno(ERROR_INVALID_NAME);
        return false;
    }
    remote_exec_win32::NativeFindData data;
    ScopedFindHandle handle(remote_exec_win32::find_first_file_native(native_path.c_str(), &data));
    if (!handle.valid()) {
        errno = last_error_to_errno(GetLastError());
        return false;
    }
    const std::uint64_t ticks =
        (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32U)
        | data.ftLastWriteTime.dwLowDateTime;
    const std::uint64_t epoch = 116444736000000000ULL;
    *time = ticks > epoch ? (ticks - epoch) / 10000U : 0U;
    return true;
}

bool file_identity(const std::string& path, FileIdentity* identity) {
    if (identity == nullptr) {
        errno = EINVAL;
        return false;
    }
    *identity = FileIdentity();
    (void)path;
    return false;
}

bool remove_path(const std::string& path) {
    int result;
    const remote_exec_win32::NativeString native =
        remote_exec_win32::native_from_utf8(path, "remove");
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    result = std::remove(native.c_str());
#else
    result = _wremove(native.c_str());
#endif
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
    (void)path;
    return false;
}

bool native_entry_name(const std::string& path, std::string* name) {
    const remote_exec_win32::NativeString native =
        remote_exec_win32::native_from_utf8(path, "FindFirstFile");
    if (has_find_wildcard(native))
        return false;
    remote_exec_win32::NativeFindData data;
    ScopedFindHandle handle(remote_exec_win32::find_first_file_native(native.c_str(), &data));
    if (!handle.valid())
        return false;
    *name = remote_exec_win32::utf8_from_native(data.cFileName, "FindFirstFile");
    return true;
}

bool remove_directory(const std::string& path) {
    const remote_exec_win32::NativeString native =
        remote_exec_win32::native_from_utf8(path, "rmdir");
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    return _rmdir(native.c_str()) == 0;
#else
    return _wrmdir(native.c_str()) == 0;
#endif
}

bool rename_path(const std::string& source, const std::string& destination) {
    const remote_exec_win32::NativeString native_source = remote_exec_win32::native_from_utf8(
        source,
        remote_exec_win32::native_api_name("MoveFile").c_str()
    );
    const remote_exec_win32::NativeString native_destination = remote_exec_win32::native_from_utf8(
        destination,
        remote_exec_win32::native_api_name("MoveFile").c_str()
    );
    DWORD last_error = ERROR_SUCCESS;
    unsigned long retry_delay_ms = 1UL;

    for (unsigned int attempt = 0U; attempt < RENAME_RETRY_ATTEMPTS; ++attempt) {
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
        const BOOL moved =
            move_file_replace_ansi(native_source.c_str(), native_destination.c_str());
#else
        const BOOL moved = MoveFileExW(
            native_source.c_str(),
            native_destination.c_str(),
            MOVEFILE_REPLACE_EXISTING
        );
#endif
        if (moved != 0) {
            return true;
        }
        last_error = GetLastError();
        if (!should_retry_rename_error(last_error) || attempt + 1U == RENAME_RETRY_ATTEMPTS) {
            errno = last_error_to_errno(last_error);
            return false;
        }
        Sleep(retry_delay_ms);
        if (retry_delay_ms < RENAME_RETRY_MAX_DELAY_MS) {
            retry_delay_ms *= 2UL;
        }
    }

    errno = last_error_to_errno(last_error);
    return false;
}

bool set_path_mode(const std::string& path, unsigned int mode) {
    const remote_exec_win32::NativeString native =
        remote_exec_win32::native_from_utf8(path, "chmod");
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    return _chmod(native.c_str(), static_cast<int>(mode)) == 0;
#else
    return _wchmod(native.c_str(), static_cast<int>(mode)) == 0;
#endif
}

bool read_symlink_target(const std::string& path, std::string* target) {
    if (target == nullptr) {
        errno = EINVAL;
        return false;
    }
    (void)path;
#ifdef ENOSYS
    errno = ENOSYS;
#else
    errno = EINVAL;
#endif
    return false;
}

bool create_symlink(const std::string& target, const std::string& path) {
    (void)target;
    (void)path;
#ifdef ENOSYS
    errno = ENOSYS;
#else
    errno = EINVAL;
#endif
    return false;
}

std::vector<DirectoryEntryInfo> read_directory_entries(
    const std::string& path,
    const std::function<void(const std::string&)>& before_append,
    bool skip_missing
) {
    std::vector<DirectoryEntryInfo> entries;
    (void)skip_missing;
    remote_exec_win32::NativeString pattern =
        remote_exec_win32::native_from_utf8(path, "FindFirstFile");
    if (!pattern.empty() && pattern[pattern.size() - 1] != remote_exec_win32::native_char('\\')
        && pattern[pattern.size() - 1] != remote_exec_win32::native_char('/')) {
        pattern.push_back(remote_exec_win32::native_char('\\'));
    }
    pattern.push_back(remote_exec_win32::native_char('*'));

    remote_exec_win32::NativeFindData find_data;
    ScopedFindHandle handle(remote_exec_win32::find_first_file_native(pattern.c_str(), &find_data));
    if (!handle.valid()) {
        const DWORD code = GetLastError();
        errno = last_error_to_errno(code);
        throw std::runtime_error(
            error_message_from_code("FindFirstFile", code) + " reading directory `" + path + "`"
        );
    }

    do {
        const std::string name =
            remote_exec_win32::utf8_from_native(find_data.cFileName, "FindFirstFile");
        if (name == "." || name == "..") {
            continue;
        }
        if (before_append)
            before_append(name);
        const bool entry_is_symlink =
            (find_data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        const bool entry_is_directory =
            !entry_is_symlink && (find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        entries.push_back(
            DirectoryEntryInfo{
                name,
                entry_is_directory,
                !entry_is_directory && !entry_is_symlink,
                entry_is_symlink
            }
        );
    } while (remote_exec_win32::find_next_file_native(handle.get(), &find_data) != 0);

    const DWORD last_error = GetLastError();
    if (last_error != ERROR_NO_MORE_FILES) {
        errno = last_error_to_errno(last_error);
        throw std::runtime_error(
            error_message_from_code("FindNextFile", last_error) + " reading directory `" + path
            + "`"
        );
    }
    sort_directory_entries(entries);
    return entries;
}

} // namespace path_utils
