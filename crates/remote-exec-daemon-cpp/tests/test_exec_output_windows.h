#pragma once

#include <cstdio>
#include <string>

#include "exec/process_session.h"
#include "platform/deadline.h"
#include "platform/win32_native_string.h"
#include "test_assert.h"
#include "test_commands.h"

// Re-execute the test binary so the writer is an external console application,
// not an echo builtin in the cmd.exe whose handles ProcessSession installed.
inline int emit_windows_exec_output() {
    const char raw_stdout[] = "raw-external-stdout\n";
    const char raw_stderr[] = "raw-external-stderr\n";
    DWORD written = 0U;
    if (!WriteFile(
            GetStdHandle(STD_OUTPUT_HANDLE),
            raw_stdout,
            sizeof(raw_stdout) - 1U,
            &written,
            nullptr
        )
        || written != sizeof(raw_stdout) - 1U)
        return 91;
    if (!WriteFile(
            GetStdHandle(STD_ERROR_HANDLE),
            raw_stderr,
            sizeof(raw_stderr) - 1U,
            &written,
            nullptr
        )
        || written != sizeof(raw_stderr) - 1U)
        return 92;
    if (std::fputs("crt-external-stdout\n", stdout) == EOF
        || std::fputs("crt-external-stderr\n", stderr) == EOF || std::fflush(stdout) != 0
        || std::fflush(stderr) != 0)
        return 93;
    return 17;
}

inline void test_windows_external_process_output() {
    // The creation flag fix applies to NT. Win9x keeps its existing backend.
    if ((GetVersion() & 0x80000000UL) != 0U)
        return;
    remote_exec_win32::NativeChar module[MAX_PATH];
    const DWORD length = remote_exec_win32::get_module_file_name_native(nullptr, module, MAX_PATH);
    TEST_ASSERT(length > 0U && length < MAX_PATH);
    const test_fs::path executable(
        remote_exec_win32::utf8_from_native(
            remote_exec_win32::NativeString(module, length),
            "test executable"
        )
    );
    const auto process = ProcessSession::launch(
        test_commands::quote_shell_path(executable) + " --emit-exec-output",
        executable.parent_path().string(),
        "cmd.exe",
        "",
        false,
        false,
        1000U
    );
    std::string output, carry;
    bool eof = false;
    platform::MonotonicDeadline deadline(5000U);
    while (!eof && !deadline.expired()) {
        output += process->read_output(false, &eof, &carry);
        if (!eof)
            platform::sleep_ms(1U);
    }
    if (!eof)
        process->cancel_output();
    TEST_ASSERT(eof);
    output += process->flush_carry(&carry);
    int code = 0, signal = 0;
    process->wait_for_exit(&code, &signal);
    TEST_ASSERT(code == 17);
    TEST_ASSERT(signal == 0);
    const char* markers[] = {
        "raw-external-stdout\n",
        "raw-external-stderr\n",
        "crt-external-stdout\n",
        "crt-external-stderr\n",
    };
    for (const auto marker : markers) {
        const auto first = output.find(marker);
        TEST_ASSERT(first != std::string::npos);
        TEST_ASSERT(output.find(marker, first + 1U) == std::string::npos);
    }
}
