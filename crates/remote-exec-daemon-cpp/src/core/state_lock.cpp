#include "core/state_lock.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>

#include "platform/path_utils.h"

#ifdef _WIN32
#include <windows.h>

#include "platform/win32_native_string.h"
#if !defined(REMOTE_EXEC_CPP_WINDOWS_NT3X) && (defined(_WIN32_WINDOWS) || _WIN32_WINNT < 0x0501)
#include <wincrypt.h>

#include "platform/win32_dynamic.h"
#define REMOTE_EXEC_CPP_UUID_CRYPTOAPI
#endif
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#ifdef _WIN32
namespace {
HANDLE create_exclusive_file(const std::string& path);
HANDLE open_lock_file(const std::string& path);

#if defined(REMOTE_EXEC_CPP_WINDOWS_NT3X)
std::mt19937_64 nt3x_uuid_generator() {
    // NT 3.x has no CryptoAPI provider. Mix machine and process information
    // for UUID uniqueness. This generator is unsuitable for credentials.
    static volatile LONG sequence = 0;
    SYSTEMTIME time = {};
    GetSystemTime(&time);
    LARGE_INTEGER counter = {};
    QueryPerformanceCounter(&counter);
    char hostname[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD hostname_size = sizeof(hostname);
    std::uint32_t hostname_hash = 2166136261U;
    if (GetComputerNameA(hostname, &hostname_size)) {
        for (DWORD i = 0; i < hostname_size; ++i) {
            hostname_hash = (hostname_hash ^ static_cast<unsigned char>(hostname[i])) * 16777619U;
        }
    }
    std::seed_seq seed{
        hostname_hash,
        static_cast<std::uint32_t>(time.wYear) * 10000U + time.wMonth * 100U + time.wDay,
        ((time.wHour * 60U + time.wMinute) * 60U + time.wSecond) * 1000U + time.wMilliseconds,
        static_cast<std::uint32_t>(GetTickCount()),
        static_cast<std::uint32_t>(counter.LowPart),
        static_cast<std::uint32_t>(counter.HighPart),
        static_cast<std::uint32_t>(GetCurrentProcessId()),
        static_cast<std::uint32_t>(InterlockedIncrement(&sequence)),
    };
    return std::mt19937_64(seed);
}
#elif defined(REMOTE_EXEC_CPP_UUID_CRYPTOAPI)
// Keep the legacy provider's RNG state across UUID requests. Reinitializing
// it for each request can repeat the same bytes on Win98.
class CryptoApiRandom {
public:
    CryptoApiRandom() : library_(LoadLibraryA("advapi32.dll")) {
        if (library_ == nullptr) {
            const DWORD error = GetLastError();
            throw std::runtime_error(
                "loading advapi32.dll failed (error " + std::to_string(error) + ")"
            );
        }
        using remote_exec_win32::proc_address_as;
        const auto acquire = proc_address_as<decltype(&CryptAcquireContextA)>(
            GetProcAddress(library_, "CryptAcquireContextA")
        );
        generate_ =
            proc_address_as<decltype(generate_)>(GetProcAddress(library_, "CryptGenRandom"));
        release_ =
            proc_address_as<decltype(release_)>(GetProcAddress(library_, "CryptReleaseContext"));
        if (!acquire || !generate_ || !release_) {
            FreeLibrary(library_);
            throw std::runtime_error("CryptoAPI random number functions are unavailable");
        }
        if (!acquire(&provider_, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
            const DWORD error = GetLastError();
            FreeLibrary(library_);
            throw std::runtime_error(
                "CryptAcquireContextA failed (error " + std::to_string(error) + ")"
            );
        }
        InitializeCriticalSection(&mutex_);
    }

    ~CryptoApiRandom() {
        DeleteCriticalSection(&mutex_);
        release_(provider_, 0);
        FreeLibrary(library_);
    }

    void fill(BYTE* bytes, DWORD size) {
        EnterCriticalSection(&mutex_);
        const BOOL generated = generate_(provider_, size, bytes);
        const DWORD error = generated ? ERROR_SUCCESS : GetLastError();
        LeaveCriticalSection(&mutex_);
        if (!generated) {
            throw std::runtime_error("CryptGenRandom failed (error " + std::to_string(error) + ")");
        }
    }

private:
    const HMODULE library_;
    HCRYPTPROV provider_ = 0;
    decltype(&CryptGenRandom) generate_;
    decltype(&CryptReleaseContext) release_;
    CRITICAL_SECTION mutex_;
};
#endif
} // namespace
#endif

std::string generate_uuid() {
#if defined(REMOTE_EXEC_CPP_UUID_CRYPTOAPI)
    // The rand_s backend used by MinGW std::random_device requires XP or later.
    static CryptoApiRandom source;
    std::uint64_t words[2];
    source.fill(reinterpret_cast<BYTE*>(words), sizeof(words));
    std::uint64_t high = words[0];
    std::uint64_t low = words[1];
#else
#if defined(_WIN32) && defined(REMOTE_EXEC_CPP_WINDOWS_NT3X)
    auto generator = nt3x_uuid_generator();
#else
    std::random_device device;
    std::mt19937_64 generator(
        (static_cast<std::uint64_t>(device()) << 32U) ^ static_cast<std::uint64_t>(device())
    );
#endif
    std::uint64_t high = generator();
    std::uint64_t low = generator();
#endif
    high = (high & 0xFFFFFFFFFFFF0FF0ULL) | 0x0000000000004000ULL;
    low = (low & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    char buffer[37];
    std::snprintf(
        buffer,
        sizeof(buffer),
        "%08x-%04x-%04x-%04x-%012llx",
        static_cast<unsigned>((high >> 32U) & 0xFFFFFFFFU),
        static_cast<unsigned>((high >> 16U) & 0xFFFFU),
        static_cast<unsigned>(high & 0xFFFFU),
        static_cast<unsigned>((low >> 48U) & 0xFFFFU),
        static_cast<unsigned long long>(low & 0xFFFFFFFFFFFFULL)
    );
    return std::string(buffer, 36);
}

FileLock::FileLock(const std::string& path)
#ifdef _WIN32
    : handle_(nullptr)
#else
    : fd_(-1)
#endif
{
#ifdef _WIN32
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
#else
    fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd_ < 0) {
        throw std::runtime_error("unable to open config lock " + path);
    }
    if (flock(fd_, LOCK_EX) != 0) {
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error("unable to lock config " + path);
    }
#endif
}

FileLock::~FileLock() {
#ifdef _WIN32
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
    }
#else
    if (fd_ >= 0) {
        (void)flock(fd_, LOCK_UN);
        ::close(fd_);
    }
#endif
}

#ifdef _WIN32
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
#endif

ExecReplayConfig default_exec_replay_config() {
    ExecReplayConfig config;
    std::string root;
#ifdef _WIN32
    const char* local = std::getenv("LOCALAPPDATA");
    if (local == nullptr) {
        local = std::getenv("APPDATA");
    }
    if (local != nullptr && local[0] != '\0') {
        root = path_utils::join_path(local, "remote-exec");
    } else {
        const char* temp = std::getenv("TEMP");
        if (temp == nullptr) {
            temp = std::getenv("TMP");
        }
        root = temp != nullptr && temp[0] != '\0' ? temp : ".";
    }
#else
    const char* state = std::getenv("XDG_STATE_HOME");
    if (state != nullptr && state[0] != '\0') {
        root = path_utils::join_path(state, "remote-exec");
    } else {
        const char* home = std::getenv("HOME");
        if (home != nullptr && home[0] != '\0') {
            root = path_utils::join_path(home, ".local/state/remote-exec");
        } else {
            const char* temp = std::getenv("TMPDIR");
            root = path_utils::join_path(
                temp != nullptr && temp[0] != '\0' ? temp : "/tmp",
                "remote-exec"
            );
        }
    }
#endif
    config.dir = path_utils::join_path(root, "replay");
    return config;
}

std::string platform_state_root() {
#ifdef _WIN32
    const char* base = std::getenv("LOCALAPPDATA");
    if (base == nullptr || *base == '\0') {
        base = std::getenv("APPDATA");
    }
    if (base == nullptr || *base == '\0') {
        return std::string();
    }
    return path_utils::join_path(path_utils::join_path(base, "remote-exec"), "");
#else
    const char* xdg = std::getenv("XDG_STATE_HOME");
    if (xdg != nullptr && *xdg != '\0') {
        return path_utils::join_path(xdg, "remote-exec");
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') {
        return std::string();
    }
    return path_utils::join_path(
        path_utils::join_path(path_utils::join_path(home, ".local"), "state"),
        "remote-exec"
    );
#endif
}

std::string daemon_state_dir(const DaemonConfig& config) {
    if (!config.state_dir.empty()) {
        return config.state_dir;
    }
    std::string root = platform_state_root();
    if (root.empty()) {
        root = ".remote-exec-state";
    }
    return path_utils::join_path(path_utils::join_path(root, "daemon"), config.daemon_id);
}

StateLock::StateLock(const std::string& state_dir, const std::string& lock_name)
#ifdef _WIN32
    : handle_(nullptr)
#else
    : fd_(-1)
#endif
{
    path_utils::create_parent_directories(path_utils::join_path(state_dir, lock_name));
    path_utils::make_directory_if_missing(state_dir);
    const std::string path = path_utils::join_path(state_dir, lock_name);
#ifdef _WIN32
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
#else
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
#endif
}

StateLock::~StateLock() {
#ifdef _WIN32
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
    }
#else
    if (fd_ >= 0) {
        (void)flock(fd_, LOCK_UN);
        ::close(fd_);
    }
#endif
}
