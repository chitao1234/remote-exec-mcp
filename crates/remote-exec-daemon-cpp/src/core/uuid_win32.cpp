#include "uuid_random.h"

#include <stdexcept>

#include <windows.h>

#if !defined(REMOTE_EXEC_CPP_WINDOWS_NT3X) && (defined(_WIN32_WINDOWS) || _WIN32_WINNT < 0x0501)
#include <wincrypt.h>

#include "platform/win32_dynamic.h"
#define REMOTE_EXEC_CPP_UUID_CRYPTOAPI
#endif

namespace {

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

UuidWords uuid_random_words() {
#if defined(REMOTE_EXEC_CPP_UUID_CRYPTOAPI)
    // The rand_s backend used by MinGW std::random_device requires XP or later.
    static CryptoApiRandom source;
    std::uint64_t words[2];
    source.fill(reinterpret_cast<BYTE*>(words), sizeof(words));
    return {words[0], words[1]};
#elif defined(REMOTE_EXEC_CPP_WINDOWS_NT3X)
    auto generator = nt3x_uuid_generator();
    return {generator(), generator()};
#else
    return standard_uuid_random_words();
#endif
}
