#include "core/state_lock.h"

#ifndef REMOTE_EXEC_CPP_NO_FILE_LOCKS

#include <cstring>
#include <stdexcept>

#include "platform/win32_native_string.h"

namespace {

HANDLE create_exclusive_file(const std::string& path) {
    const remote_exec_win32::NativeString native =
        remote_exec_win32::native_from_utf8(path, "state lock");
    return remote_exec_win32::create_file_native(
        native.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
}

HANDLE open_lock_file(const std::string& path) {
    const remote_exec_win32::NativeString native =
        remote_exec_win32::native_from_utf8(path, "config lock");
    return remote_exec_win32::create_file_native(
        native.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        // Keep the lock inode stable while other loaders wait for it.
        // FILE_SHARE_DELETE is also unsupported by Windows 95/98/Me.
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
}

} // namespace

FileLock::FileLock(const std::string& path) {
    const HANDLE handle = open_lock_file(path);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        throw std::runtime_error(
            "unable to open config lock " + path + " (error " + std::to_string(error) + ")"
        );
    }
#if defined(_WIN32_WINDOWS)
    for (;;) {
        if (LockFile(handle, 0, 0, MAXDWORD, 0)) {
            break;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_LOCK_VIOLATION) {
            CloseHandle(handle);
            throw std::runtime_error(
                "unable to lock config " + path + " (error " + std::to_string(error) + ")"
            );
        }
        Sleep(10);
    }
#else
    OVERLAPPED overlapped;
    std::memset(&overlapped, 0, sizeof(overlapped));
    if (!LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlapped)) {
        const DWORD error = GetLastError();
        CloseHandle(handle);
        throw std::runtime_error(
            "unable to lock config " + path + " (error " + std::to_string(error) + ")"
        );
    }
#endif
    handle_ = handle;
}

FileLock::~FileLock() {
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
    }
}

void StateLock::acquire(const std::string& state_dir, const std::string& path) {
    const HANDLE handle = create_exclusive_file(path);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION) {
            throw std::runtime_error(
                "state directory `" + state_dir + "` is already in use by another process"
            );
        }
        throw std::runtime_error(
            "unable to open state lock " + path + " (error " + std::to_string(error) + ")"
        );
    }
    handle_ = handle;
}

StateLock::~StateLock() {
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
    }
}

#endif
