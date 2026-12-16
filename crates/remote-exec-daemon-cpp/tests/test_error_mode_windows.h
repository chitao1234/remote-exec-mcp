#pragma once

#include <cstdio>
#include <vector>

#include "platform/platform.h"
#include "platform/win32_native_string.h"
#include "platform/win32_scoped.h"
#include "test_assert.h"
#include "test_commands.h"

namespace error_mode_testing {

inline bool under_wine() {
    const auto native = GetModuleHandleA("ntdll.dll");
    return native != nullptr && GetProcAddress(native, "wine_get_version") != nullptr;
}

inline UINT current_mode() {
    const UINT previous = SetErrorMode(0U);
    SetErrorMode(previous);
    return previous;
}

inline bool run_child(const char* mode, DWORD timeout_ms, DWORD* exit_code) {
    const auto executable = test_commands::executable_path();
    const auto application =
        remote_exec_win32::native_from_utf8(executable.string(), "error-mode test");
    const auto command = remote_exec_win32::native_from_utf8(
        test_commands::quote_shell_path(executable) + " " + mode,
        "error-mode test"
    );
    std::vector<remote_exec_win32::NativeChar> mutable_command(command.begin(), command.end());
    mutable_command.push_back(remote_exec_win32::native_char('\0'));

    remote_exec_win32::NativeStartupInfo startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION spawned = {};
    if (!remote_exec_win32::create_process_native(
            application.c_str(),
            mutable_command.data(),
            nullptr,
            nullptr,
            FALSE,
            0U,
            nullptr,
            nullptr,
            &startup,
            &spawned
        )) {
        return false;
    }

    UniqueHandle process(spawned.hProcess), thread(spawned.hThread);
    const DWORD waited = WaitForSingleObject(process.get(), timeout_ms);
    if (waited != WAIT_OBJECT_0) {
        TerminateProcess(process.get(), 97U);
        WaitForSingleObject(process.get(), 3000U);
        return false;
    }
    return GetExitCodeProcess(process.get(), exit_code) != FALSE;
}

inline int child(bool crash) {
    const UINT expected = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX;
    if ((current_mode() & expected) != expected)
        return 91;
    if (crash)
        RaiseException(EXCEPTION_ACCESS_VIOLATION, EXCEPTION_NONCONTINUABLE, 0U, nullptr);
    return 0;
}

inline int worker() {
    // Isolate this process-wide setting from the test runner and its other suites.
    const UINT seeded = current_mode() | SEM_NOOPENFILEERRORBOX;
    SetErrorMode(seeded);
    platform::initialize_process_error_mode();
    const UINT expected = seeded | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX;
    if (current_mode() != expected)
        return 92;
    platform::initialize_process_error_mode();
    if (current_mode() != expected)
        return 93;

    DWORD code = 0U;
    if (!run_child("--error-mode-child", 5000U, &code) || code != 0U)
        return 94;
    if (!run_child("--error-mode-crash", 5000U, &code))
        return 95;

    const bool expected_crash_code =
        (GetVersion() & 0x80000000UL) != 0U ? code != 0U : code == EXCEPTION_ACCESS_VIOLATION;
    return expected_crash_code ? 0 : 96;
}

inline void test_startup() {
    if (under_wine()) {
        std::puts("Skipping process error-mode inheritance test under Wine");
        return;
    }

    DWORD code = 0U;
    TEST_ASSERT(run_child("--error-mode-worker", 15000U, &code));
    TEST_ASSERT_EQ((code), (0U));
    std::puts("process error-mode initialization and inheritance passed");
}

} // namespace error_mode_testing
