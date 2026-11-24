#pragma once

#include <cstdio>
#include <string>
#include <vector>

#include "exec/process_session.h"
#include "platform/deadline.h"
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

inline int child(bool crash) {
    const UINT expected = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX;
    if (!under_wine() && (current_mode() & expected) != expected)
        return 91;
    // Wine drops this mode even for a direct native CreateProcess call. Keep
    // exercising output/crash handling there without weakening native checks.
    if (under_wine())
        platform::initialize_process_error_mode();
    std::fputs("error-mode-stdout\n", stdout);
    std::fputs("error-mode-stderr\n", stderr);
    std::fflush(stdout);
    std::fflush(stderr);
    if (crash)
        RaiseException(EXCEPTION_ACCESS_VIOLATION, EXCEPTION_NONCONTINUABLE, 0U, nullptr);
    return 17;
}

inline int worker() {
    // This isolated process seeds an unrelated inherited flag. No policy
    // changes leak into the test runner or its other suites.
    const UINT seeded = current_mode() | SEM_NOOPENFILEERRORBOX;
    SetErrorMode(seeded);
    platform::initialize_process_error_mode();
    const UINT expected = seeded | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX;
    if (current_mode() != expected)
        return 92;
    platform::initialize_process_error_mode();
    if (current_mode() != expected)
        return 93;

    const auto executable = test_commands::executable_path();
    for (unsigned variant = 0U; variant != 2U; ++variant) {
        // Use the real pipe backend and a direct native child. COMMAND.COM on
        // Win9x resets the mode of programs it starts; it cannot test inheritance.
        const auto process = ProcessSession::launch(
            variant == 0U ? "--error-mode-child" : "--error-mode-crash",
            executable.parent_path().string(),
            executable.string(),
            "",
            false,
            false,
            1000U
        );
        bool eof = false, exited = false;
        int code = 0, signal = 0;
        std::string output, carry;
        platform::MonotonicDeadline deadline(5000U);
        while ((!eof || !exited) && !deadline.expired()) {
            if (!eof)
                output += process->read_output(false, &eof, &carry);
            if (!exited) {
                exited = process->has_exited(&code, &signal);
                if (exited)
                    process->finish_output();
            }
            if (!eof || !exited)
                platform::sleep_ms(1U);
        }
        if (!eof || !exited) {
            process->terminate();
            process->cancel_output();
            return 94;
        }
        output += process->flush_carry(&carry);
        if (signal != 0 || output.find("error-mode-stdout\n") == std::string::npos
            || output.find("error-mode-stderr\n") == std::string::npos)
            return 95;
        const bool expected_code = variant == 0U ? code == 17
                                   : (GetVersion() & 0x80000000UL) != 0U
                                       ? code != 0
                                       : static_cast<DWORD>(code) == EXCEPTION_ACCESS_VIOLATION;
        if (!expected_code)
            return 96;
    }
    return 0;
}

inline void test_startup() {
    if (under_wine())
        std::puts("Wine drops child error modes: native inheritance assertions skipped");
    const auto executable = test_commands::executable_path();
    const auto application =
        remote_exec_win32::native_from_utf8(executable.string(), "error-mode test");
    const auto command = remote_exec_win32::native_from_utf8(
        test_commands::quote_shell_path(executable) + " --error-mode-worker",
        "error-mode test"
    );
    std::vector<remote_exec_win32::NativeChar> mutable_command(command.begin(), command.end());
    mutable_command.push_back(remote_exec_win32::native_char('\0'));
    remote_exec_win32::NativeStartupInfo startup = {};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION spawned = {};
    TEST_ASSERT(
        remote_exec_win32::create_process_native(
            application.c_str(),
            mutable_command.data(),
            nullptr,
            nullptr,
            TRUE,
            0U,
            nullptr,
            nullptr,
            &startup,
            &spawned
        )
    );
    UniqueHandle process(spawned.hProcess), thread(spawned.hThread);
    const DWORD waited = WaitForSingleObject(process.get(), 15000U);
    if (waited != WAIT_OBJECT_0) {
        TerminateProcess(process.get(), 97U);
        WaitForSingleObject(process.get(), 3000U);
    }
    TEST_ASSERT_EQ((waited), (WAIT_OBJECT_0));
    DWORD code = 0U;
    TEST_ASSERT(GetExitCodeProcess(process.get(), &code));
    TEST_ASSERT_EQ((code), (0U));
    // COMMAND.COM's own exit status is not a reliable suite result.
    std::puts("error-mode startup, output and crash checks passed");
}

} // namespace error_mode_testing
