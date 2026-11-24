#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "exec/process_session.h"
#include "platform/deadline.h"
#include "platform/win32_native_string.h"
#include "platform/win32_process_launch.h"
#include "platform/win32_socket_compat.h"
#include "test_assert.h"
#include "test_commands.h"

// Re-execute the test binary so the writer is an external console application,
// not an echo builtin in the cmd.exe whose handles ProcessSession installed.
inline int emit_windows_exec_output() {
    const char* inherited = std::getenv("REMOTE_EXEC_TEST_ENV");
    if (inherited == nullptr || std::string(inherited) != "environment-inherited")
        return 90;
    WSADATA network;
    if (WSAStartup(MAKEWORD(1, 1), &network) != 0)
        return 94;
    const SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (probe == INVALID_SOCKET) {
        WSACleanup();
        return 95;
    }
    closesocket(probe);
    WSACleanup();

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
    if (std::fputs("winsock-child-output\n", stdout) == EOF
        || std::fputs("crt-external-stdout\n", stdout) == EOF
        || std::fputs("crt-external-stderr\n", stderr) == EOF || std::fflush(stdout) != 0
        || std::fflush(stderr) != 0)
        return 93;
    return 17;
}

class ScopedProcessEnvironment {
public:
    ScopedProcessEnvironment(const char* name, const char* value)
        : name_(name), previous_(), existed_(false) {
        const DWORD length = GetEnvironmentVariableA(name, nullptr, 0U);
        if (length != 0U) {
            std::vector<char> buffer(length);
            const DWORD received = GetEnvironmentVariableA(name, buffer.data(), length);
            if (received != 0U && received < length) {
                previous_.assign(buffer.data(), received);
                existed_ = true;
            }
        }
        TEST_ASSERT_NE((SetEnvironmentVariableA(name, value)), (FALSE));
    }

    ~ScopedProcessEnvironment() {
        SetEnvironmentVariableA(name_.c_str(), existed_ ? previous_.c_str() : nullptr);
    }

private:
    std::string name_;
    std::string previous_;
    bool existed_;
};

inline void test_windows_exec_application_selection() {
    using remote_exec_win32::needs_explicit_exec_application;
#ifdef REMOTE_EXEC_CPP_WINDOWS_NT3X
    TEST_ASSERT(needs_explicit_exec_application(0x01ff0a03U));
    TEST_ASSERT(needs_explicit_exec_application(0x03273203U)); // NT 3.50, build 807
#else
    TEST_ASSERT(!needs_explicit_exec_application(0x01ff0a03U));
    TEST_ASSERT(!needs_explicit_exec_application(0x03273203U));
#endif
    TEST_ASSERT(!needs_explicit_exec_application(0x00003303U)); // NT 3.51
    TEST_ASSERT(!needs_explicit_exec_application(0x00000004U)); // NT 4
    TEST_ASSERT(!needs_explicit_exec_application(0x00000105U)); // XP
    TEST_ASSERT(!needs_explicit_exec_application(0x80000a03U)); // Not NT
    TEST_ASSERT(!needs_explicit_exec_application(0x80003203U));

    const auto full = remote_exec_win32::explicit_exec_application("cmd.exe");
    TEST_ASSERT_EQ((full), (remote_exec_win32::explicit_exec_application("cmd")));
    TEST_ASSERT_EQ(
        (full),
        (remote_exec_win32::explicit_exec_application(
            remote_exec_win32::utf8_from_native(full, "test shell")
        ))
    );
    const auto relative = remote_exec_win32::explicit_exec_application(".\\shell space\\cmd");
    const auto relative_text = remote_exec_win32::utf8_from_native(relative, "test shell");
    TEST_ASSERT_NE((relative_text.find("shell space\\cmd.exe")), (std::string::npos));
    TEST_ASSERT(relative_text.size() > std::string(".\\shell space\\cmd.exe").size());
    bool failed = false;
    try {
        (void)remote_exec_win32::explicit_exec_application("remote-exec-absent-shell-test.exe");
    } catch (const std::exception& error) {
        const std::string message = error.what();
        failed = message.find("SearchPath") != std::string::npos
                 && message.find("remote-exec-absent-shell-test.exe") != std::string::npos;
    }
    TEST_ASSERT(failed);
}

inline void test_windows_external_process_output_for_shell(
    const std::string& shell,
    bool redirected = false
) {
    // The creation flag fix applies to NT. Win9x keeps its existing backend.
    if ((GetVersion() & 0x80000000UL) != 0U)
        return;
    const auto executable = test_commands::executable_path();
    test_fs::path root;
    std::string command = test_commands::quote_shell_path(executable) + " --emit-exec-output";
    if (redirected) {
        root = test_fs::unique_test_root("cpp-output-redirect");
        command += " >" + test_commands::quote_shell_path(root / "stdout.txt") + " 2>&1";
    }
    const auto process = ProcessSession::launch(
        command,
        executable.parent_path().string(),
        shell,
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
    TEST_ASSERT_EQ((code), (17));
    TEST_ASSERT_EQ((signal), (0));
    if (redirected) {
        TEST_ASSERT(output.empty());
        output = test_fs::read_file_bytes(root / "stdout.txt");
        output.erase(std::remove(output.begin(), output.end(), '\r'), output.end());
        test_fs::remove_all(root);
    }
    const char* markers[] = {
        "winsock-child-output\n",
        "raw-external-stdout\n",
        "raw-external-stderr\n",
        "crt-external-stdout\n",
        "crt-external-stderr\n",
    };
    for (const auto marker : markers) {
        const auto first = output.find(marker);
        TEST_ASSERT_NE((first), (std::string::npos));
        TEST_ASSERT_EQ((output.find(marker, first + 1U)), (std::string::npos));
    }
}

inline void test_windows_external_process_output() {
    if ((GetVersion() & 0x80000000UL) != 0U)
        return;
    ScopedProcessEnvironment environment("REMOTE_EXEC_TEST_ENV", "environment-inherited");
    test_windows_exec_application_selection();
    test_windows_external_process_output_for_shell("cmd.exe");
    test_windows_external_process_output_for_shell("cmd");
    test_windows_external_process_output_for_shell(
        remote_exec_win32::utf8_from_native(
            remote_exec_win32::explicit_exec_application("cmd.exe"),
            "test shell"
        )
    );
    test_windows_external_process_output_for_shell("cmd.exe", true);
}
