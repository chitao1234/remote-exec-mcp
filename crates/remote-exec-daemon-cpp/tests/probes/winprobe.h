#pragma once

#include <cstdarg>
#include <cstdio>
#include <exception>
#include <typeinfo>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "platform/win32_scoped.h"

namespace winprobe {

// Bootstrap diagnostics must work before the CRT's formatted output is tested.
inline void bootstrap(const char* message) {
    DWORD length = 0U;
    while (message[length] != '\0')
        ++length;
    DWORD written = 0U;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, length, &written, nullptr);
}

inline void print(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::putchar('\n');
    std::fflush(stdout);
}

// Capture GetLastError at the call site, before formatting or handle cleanup.
inline void error(const char* operation, DWORD code) {
    char* message = nullptr;
    const DWORD length = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        code,
        0U,
        reinterpret_cast<char*>(&message),
        0U,
        nullptr
    );
    print("FAIL operation=%s win32=%lu (0x%08lx)", operation, code, code);
    if (length) {
        print("  %s", message);
        LocalFree(message);
    }
}

inline void exception(const char* operation, const std::exception& failure, unsigned depth = 0U) {
    print(
        "EXCEPTION operation=%s depth=%u type=%s what=%s",
        operation,
        depth,
        typeid(failure).name(),
        failure.what()
    );
    try {
        std::rethrow_if_nested(failure);
    } catch (const std::exception& nested) {
        exception(operation, nested, depth + 1U);
    } catch (...) {
        print("EXCEPTION operation=%s depth=%u non-standard exception", operation, depth + 1U);
    }
}

inline LONG WINAPI native_exception(EXCEPTION_POINTERS* failure) {
    print(
        "NATIVE EXCEPTION code=0x%08lx address=%p flags=0x%08lx thread=%lu",
        failure->ExceptionRecord->ExceptionCode,
        failure->ExceptionRecord->ExceptionAddress,
        failure->ExceptionRecord->ExceptionFlags,
        GetCurrentThreadId()
    );
    for (DWORD i = 0U; i < failure->ExceptionRecord->NumberParameters; ++i)
        print(
            "  parameter[%lu]=0x%lx",
            i,
            static_cast<unsigned long>(failure->ExceptionRecord->ExceptionInformation[i])
        );
    const char* modules[] = {"kernel32.dll", "ntdll.dll", "msvcrt20.dll", "wsock32.dll"};
    const ULONG_PTR fault = reinterpret_cast<ULONG_PTR>(failure->ExceptionRecord->ExceptionAddress);
    for (const auto name : modules) {
        const HMODULE module = GetModuleHandleA(name);
        if (!module)
            continue;
        const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(module);
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (fault >= base && fault - base < pe->OptionalHeader.SizeOfImage)
            print(
                "  module=%s base=%p offset=0x%lx",
                name,
                module,
                static_cast<unsigned long>(fault - base)
            );
    }
#if defined(__i386__) || defined(_M_IX86)
    const auto context = failure->ContextRecord;
    print(
        "  EIP=%08lx ESP=%08lx EBP=%08lx EAX=%08lx EBX=%08lx ECX=%08lx EDX=%08lx ESI=%08lx "
        "EDI=%08lx",
        context->Eip,
        context->Esp,
        context->Ebp,
        context->Eax,
        context->Ebx,
        context->Ecx,
        context->Edx,
        context->Esi,
        context->Edi
    );
#endif
    return EXCEPTION_EXECUTE_HANDLER;
}

class Watchdog {
public:
    Watchdog() {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        SetUnhandledExceptionFilter(native_exception);
        bootstrap("BOOT v2: handlers installed; CreateEventA next\r\n");
        done_.reset(CreateEventA(nullptr, TRUE, FALSE, nullptr));
        if (!done_.valid()) {
            error("CreateEvent(watchdog)", GetLastError());
            ExitProcess(125U);
        }
        bootstrap("BOOT v2: event created; CreateThread with non-null thread ID next\r\n");
        DWORD thread_id = 0U;
        thread_.reset(CreateThread(nullptr, 0U, run, done_.get(), 0U, &thread_id));
        if (!thread_.valid()) {
            error("CreateThread(watchdog)", GetLastError());
            ExitProcess(125U);
        }
        bootstrap("BOOT v2: watchdog created; CRT output next\r\n");
    }
    ~Watchdog() {
        SetEvent(done_.get());
        WaitForSingleObject(thread_.get(), INFINITE);
    }

private:
    static DWORD WINAPI run(void* done) {
        if (WaitForSingleObject(static_cast<HANDLE>(done), 20000U) != WAIT_OBJECT_0) {
            print("TIMEOUT after 20 seconds; last printed stage identifies the blocked operation");
            ExitProcess(124U);
        }
        return 0U;
    }
    UniqueHandle done_;
    UniqueHandle thread_;
};

inline int emit() {
    const char output[] = "WIN32-STDOUT\n";
    const char errors[] = "WIN32-STDERR\n";
    DWORD written = 0U;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), output, sizeof(output) - 1U, &written, nullptr)
        || written != sizeof(output) - 1U)
        return 91;
    if (!WriteFile(GetStdHandle(STD_ERROR_HANDLE), errors, sizeof(errors) - 1U, &written, nullptr)
        || written != sizeof(errors) - 1U)
        return 92;
    if (std::fputs("CRT-STDOUT\n", stdout) == EOF || std::fputs("CRT-STDERR\n", stderr) == EOF
        || std::fflush(stdout) != 0 || std::fflush(stderr) != 0)
        return 93;
    return 17;
}

} // namespace winprobe
