#pragma once

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "generated/wire_types.h"
#include "test_filesystem.h"

namespace test_commands {

#ifdef _WIN32
inline test_fs::path executable_path() {
    remote_exec_win32::NativeChar module[MAX_PATH];
    const DWORD length = remote_exec_win32::get_module_file_name_native(nullptr, module, MAX_PATH);
    if (length == 0U || length >= MAX_PATH)
        throw std::runtime_error("unable to locate test executable");
    return test_fs::path(
        remote_exec_win32::utf8_from_native(
            remote_exec_win32::NativeString(module, length),
            "test executable"
        )
    );
}
#endif

#ifdef _WIN32
// Test programs using delay_command dispatch this before their normal suite.
// System ping implementations do not all wait between loopback requests.
inline bool run_delay_fixture(int argc, char** argv) {
    if (argc != 3)
        return false;
    std::string command;
    if (std::string(argv[1]) == "--test-delay" || std::string(argv[1]) == "--test-delay-ready")
        command = std::string(argv[1]) + " " + argv[2];
    else if (std::string(argv[1]) == "/C")
        command = argv[2];
    else
        return false;
    std::istringstream input(command);
    std::string operation;
    unsigned long milliseconds = 0U;
    if (!(input >> operation >> milliseconds)
        || (operation != "--test-delay" && operation != "--test-delay-ready") || !input.eof())
        return false;
    if (operation == "--test-delay-ready") {
        std::fputs("READY\n", stdout);
        std::fflush(stdout);
    }
    Sleep(milliseconds);
    return true;
}
#endif

inline unsigned long seconds_for_delay(unsigned long milliseconds) {
    return milliseconds == 0UL ? 1UL : (milliseconds + 999UL) / 1000UL;
}

inline std::string quote_shell_path(const test_fs::path& path) {
#ifdef _WIN32
    return "\"" + path.string() + "\"";
#else
    std::string quoted("'");
    const std::string value = path.string();
    for (std::string::size_type i = 0; i < value.size(); ++i) {
        if (value[i] == '\'') {
            quoted += "'\\''";
        } else {
            quoted.push_back(value[i]);
        }
    }
    quoted += "'";
    return quoted;
#endif
}

// A single shell command that waits without producing output. Windows 9x
// COMMAND.COM does not support `&` or `&&`, so callers must not chain commands.
inline std::string delay_command(unsigned long milliseconds) {
#ifdef _WIN32
    return quote_shell_path(executable_path()) + " --test-delay " + std::to_string(milliseconds);
#else
    std::ostringstream command;
    command << "sleep " << seconds_for_delay(milliseconds);
    return command.str();
#endif
}

inline remote_exec::wire::ExecStartRequest delay_request(unsigned long milliseconds) {
    remote_exec::wire::ExecStartRequest request;
#ifdef _WIN32
    // Keep the waiting process as the owned root. NT 3.x cannot enumerate a
    // cmd.exe grandchild with Toolhelp when the test cancels its source.
    request.cmd = "--test-delay " + std::to_string(milliseconds);
    request.shell.has = true;
    request.shell.value = executable_path().string();
#else
    request.cmd = delay_command(milliseconds);
#endif
    request.tty = false;
    return request;
}

// Returns a command that waits and then writes `text` to stdout. On Windows
// the delay and echo go into a small batch file because COMMAND.COM cannot
// chain commands. On POSIX one shell command is enough.
inline std::string echo_after_delay(
    const test_fs::path& root,
    const std::string& text,
    unsigned long milliseconds
) {
#ifdef _WIN32
    const test_fs::path script = root / "echo_after_delay.bat";
    std::ofstream output(script.string().c_str(), std::ios::binary | std::ios::trunc);
    output << "@echo off\r\n";
    output << delay_command(milliseconds) << "\r\n";
    output << "echo " << text << "\r\n";
    output.close();
    return quote_shell_path(script);
#else
    (void)root;
    std::ostringstream command;
    command << delay_command(milliseconds) << "; printf '%s\\n' '" << text << "'";
    return command.str();
#endif
}

} // namespace test_commands
