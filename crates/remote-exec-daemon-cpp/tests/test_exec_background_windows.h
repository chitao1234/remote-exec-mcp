#pragma once
#include "platform/platform_macro.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

#include "platform/path_utils.h"
#include "platform/win32_process_launch.h"
#include "platform/win32_scoped.h"
#include "test_assert.h"
#include "test_commands.h"

namespace test_exec_background_windows {

inline bool write_marker(DWORD standard, const char* marker, DWORD size) {
    DWORD written = 0U;
    return WriteFile(GetStdHandle(standard), marker, size, &written, nullptr) && written == size;
}

inline int child(const char* ready_argument) {
    std::uintptr_t value = 0U;
    std::istringstream input(ready_argument);
    if (!(input >> value))
        return 91;
    UniqueHandle ready(reinterpret_cast<HANDLE>(value));
    const char early[] = "background-early\r\n";
    if (!write_marker(STD_OUTPUT_HANDLE, early, sizeof(early) - 1U) || !SetEvent(ready.get()))
        return 92;
    ready.reset();
    // A late write after the former 250ms cutoff, then a writer that keeps the
    // inherited endpoint open well beyond the fixed three-second drain.
    Sleep(600U);
    const char late[] = "background-late\r\n";
    if (!write_marker(STD_ERROR_HANDLE, late, sizeof(late) - 1U))
        return 93;
    Sleep(6000U); // Bounds the fixture even if the parent test aborts.
    return 0;
}

inline int root(const char* pid_file, int code) {
    SECURITY_ATTRIBUTES security = {sizeof(security), nullptr, TRUE};
    UniqueHandle ready(CreateEventA(&security, TRUE, FALSE, nullptr));
    if (!ready.valid())
        return 94;
    const auto executable = test_commands::executable_path();
    std::ostringstream command;
    command << test_commands::quote_shell_path(executable) << " --exec-background-child "
            << reinterpret_cast<std::uintptr_t>(ready.get());
    const auto native = remote_exec_win32::native_from_utf8(command.str(), "background fixture");
    std::vector<remote_exec_win32::NativeChar> mutable_command(native.begin(), native.end());
    mutable_command.push_back(remote_exec_win32::native_char('\0'));
    remote_exec_win32::NativeStartupInfo startup = {};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION spawned = {};
    const auto application =
        remote_exec_win32::native_from_utf8(executable.string(), "background fixture");
    if (!remote_exec_win32::create_process_native(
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
        )) {
        const DWORD error = GetLastError();
        std::fprintf(
            stderr,
            "background fixture child `%s`: %s\n",
            executable.string().c_str(),
            error_message_from_code("CreateProcess", error).c_str()
        );
        std::fflush(stderr);
        return 95;
    }
    UniqueHandle process(spawned.hProcess), thread(spawned.hThread);
    std::ostringstream pids;
    pids << GetCurrentProcessId() << ' ' << spawned.dwProcessId << '\n';
    const std::string pending = std::string(pid_file) + ".tmp";
    test_fs::write_file_bytes(test_fs::path(pending), pids.str());
    if (!path_utils::rename_path(pending, pid_file))
        return 98;
    HANDLE waits[] = {ready.get(), process.get()};
    if (WaitForMultipleObjects(2U, waits, FALSE, 3000U) != WAIT_OBJECT_0)
        return 96;
    // Returning a nonzero code must not authorize cleanup of this live child.
    return code;
}

class ChildGuard {
public:
    explicit ChildGuard(DWORD pid)
        : process_(OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid)) {}
    ~ChildGuard() { stop(); }
    bool alive() const {
        return process_.valid() && WaitForSingleObject(process_.get(), 0U) == WAIT_TIMEOUT;
    }
    void stop() {
        if (!alive())
            return;
        TEST_ASSERT(TerminateProcess(process_.get(), 0U));
        TEST_ASSERT_EQ((WaitForSingleObject(process_.get(), 3000U)), (WAIT_OBJECT_0));
    }

private:
    UniqueHandle process_;
};

} // namespace test_exec_background_windows

// Dispatch before networking/test argument handling. The same external exe
// supplies root and child fixtures in native test bundles without extra tools.
inline bool run_windows_exec_background_fixture(int argc, char** argv, int* exit_code) {
    if (argc == 3 && std::string(argv[1]) == "/C") {
        // An explicit custom shell lets the exit-259 test observe the fixture
        // process itself. Wine's cmd.exe maps an external program's 259 to 0.
        std::string mode, pid_file;
        int code = 0;
        std::istringstream input(argv[2]);
        if (input >> mode >> pid_file >> code && mode == "--exec-background-root") {
            *exit_code = test_exec_background_windows::root(pid_file.c_str(), code);
            return true;
        }
    }
    if (argc == 3 && std::string(argv[1]) == "--exec-background-child") {
        *exit_code = test_exec_background_windows::child(argv[2]);
        return true;
    }
    if ((argc == 3 || argc == 4) && std::string(argv[1]) == "--exec-background-root") {
        int code = 17;
        if (argc == 4) {
            std::istringstream input(argv[3]);
            if (!(input >> code)) {
                *exit_code = 97;
                return true;
            }
        }
        *exit_code = test_exec_background_windows::root(argv[2], code);
        return true;
    }
    return false;
}

#endif
