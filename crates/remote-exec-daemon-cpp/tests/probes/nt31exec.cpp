// Exercises the daemon's actual environment, replay and process backends locally.
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "exec/exec_replay_log.h"
#include "exec/process_session.h"
#include "platform/path_utils.h"
#include "platform/platform.h"
#include "platform/win32_native_string.h"
#include "platform/win32_socket_compat.h"
#include "winprobe.h"

namespace {

const char* kEnvironmentProbeName = "NT31_PROCESS_ENV_PROBE";
const char* kEnvironmentProbeValue = "environment-inherited";

class EnvironmentProbeScope {
public:
    explicit EnvironmentProbeScope(bool active) : previous_(), existed_(false), valid_(true) {
        if (!active)
            return;
        const DWORD length = GetEnvironmentVariableA(kEnvironmentProbeName, nullptr, 0U);
        if (length != 0U) {
            std::vector<char> buffer(length);
            const DWORD received =
                GetEnvironmentVariableA(kEnvironmentProbeName, buffer.data(), length);
            if (received != 0U && received < length) {
                previous_.assign(buffer.data(), received);
                existed_ = true;
            }
        }
        valid_ = SetEnvironmentVariableA(kEnvironmentProbeName, kEnvironmentProbeValue) != FALSE;
    }

    ~EnvironmentProbeScope() {
        if (valid_)
            SetEnvironmentVariableA(kEnvironmentProbeName, existed_ ? previous_.c_str() : nullptr);
    }

    bool valid() const { return valid_; }

private:
    std::string previous_;
    bool existed_;
    bool valid_;
};

int emit_environment_socket_result() {
    const char* value = std::getenv(kEnvironmentProbeName);
    if (value == nullptr || std::strcmp(value, kEnvironmentProbeValue) != 0) {
        winprobe::print("FAIL inherited process environment marker is missing");
        return 31;
    }
    const char* system_root = std::getenv("SYSTEMROOT");
    winprobe::print("child SYSTEMROOT=%s", system_root == nullptr ? "<missing>" : system_root);
    WSADATA data = {};
    const int startup = WSAStartup(MAKEWORD(1, 1), &data);
    if (startup != 0) {
        winprobe::print("FAIL child WSAStartup(1.1) status=%d", startup);
        return 32;
    }
    const SOCKET socket_handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_handle == INVALID_SOCKET) {
        const int error = WSAGetLastError();
        WSACleanup();
        winprobe::print("FAIL child socket() error=%d", error);
        return 33;
    }
    closesocket(socket_handle);
    WSACleanup();
    winprobe::print("ENVIRONMENT-SOCKET-PASS");
    return 0;
}

bool environment() {
    winprobe::print("STAGE environment_strings_block_native (daemon NT31 implementation)");
    const auto block = remote_exec_win32::environment_strings_block_native();
    std::size_t entries = 0U;
    for (std::size_t i = 0U; i + 1U < block.size(); ++i)
        if (block[i] == 0)
            ++entries;
    winprobe::print(
        "environment char_width=%u chars=%u entries=%u double_terminated=%d",
        static_cast<unsigned>(sizeof(block[0])),
        static_cast<unsigned>(block.size()),
        static_cast<unsigned>(entries),
        block.size() >= 2U && block[block.size() - 1U] == 0 && block[block.size() - 2U] == 0
    );
    return block.size() >= 2U && block.back() == 0;
}

bool replay() {
    winprobe::print("STAGE memory ExecReplayLog append/read");
    const std::string marker = "replay-output\n";
    ExecReplayLog memory(1024U);
    const bool memory_ok = memory.append(marker) && memory.read(0U, 1024U).bytes == marker;
    winprobe::print("memory replay=%s", memory_ok ? "PASS" : "FAIL");
    char path[MAX_PATH];
    if (!GetTempFileNameA(".", "rxp", 0U, path)) {
        winprobe::error("GetTempFileNameA(replay)", GetLastError());
        return false;
    }
    bool file_ok = false;
    try {
        winprobe::print("STAGE file ExecReplayLog path=%s", path);
        ScopedFile backing(path_utils::open_file(path, "r+b"));
        if (!backing.valid()) {
            const int open_error = errno;
            winprobe::print(
                "FAIL opening reserved replay file path=%s errno=%d text=%s",
                path,
                open_error,
                std::strerror(open_error)
            );
            DeleteFileA(path);
            return false;
        }
        ExecReplayLog file(path, 1024U, std::move(backing));
        const bool appended = file.append(marker);
        const int append_errno = errno;
        winprobe::print("replay append ok=%d errno_snapshot=%d", appended, append_errno);
        if (appended) {
            const auto read = file.read(0U, 1024U);
            winprobe::print(
                "replay read offset=%llu bytes=%u",
                static_cast<unsigned long long>(read.from_offset),
                static_cast<unsigned>(read.bytes.size())
            );
            file_ok = read.bytes == marker;
        }
        file.mark_discard();
        winprobe::print("replay cleanup ok=%d", file.discard_files());
    } catch (...) {
        DeleteFileA(path);
        throw;
    }
    DeleteFileA(path);
    return memory_ok && file_ok;
}

bool process(
    const char* name,
    const std::string& executable,
    const std::string& workdir,
    const std::string& shell
) {
    const bool cancel = std::strcmp(name, "cancel") == 0;
    const bool builtin = std::strcmp(name, "builtin") == 0;
    const bool block = std::strcmp(name, "blocking") == 0;
    const bool environment_socket = std::strcmp(name, "environment-socket") == 0;
    EnvironmentProbeScope environment_probe(environment_socket);
    if (environment_socket && !environment_probe.valid()) {
        winprobe::error("SetEnvironmentVariableA", GetLastError());
        return false;
    }
    const std::string command = builtin
                                    ? "echo BUILTIN-OUTPUT"
                                    : "\"" + executable
                                          + (environment_socket ? "\" --environment-socket-child"
                                             : cancel           ? "\" --quiet"
                                                                : "\" --emit");
    std::unique_ptr<ProcessSession> session;
    std::thread canceller;
    std::atomic<bool> cancellation_sent(false);
    const char* phase = "ProcessSession::launch";
    bool ok = false;
    try {
        winprobe::print(
            "STAGE %s: launch shell=%s workdir=%s cmd=%s login=false tty=false",
            name,
            shell.c_str(),
            workdir.c_str(),
            command.c_str()
        );
        session = ProcessSession::launch(command, workdir, shell, "", false, false, 1000U);
        winprobe::print("STAGE %s: launch returned; beginning read_output", name);
        std::string output, carry;
        bool eof = false;
        int code = -1, signal = -1;
        const DWORD start = GetTickCount();
        while (!eof && GetTickCount() - start < 7000U) {
            phase = "ProcessSession::read_output";
            output += session->read_output(block, &eof, &carry);
            if (cancel && output.find("PROBE-READY\n") != std::string::npos) {
                phase = "blocking reader cancellation";
                canceller = std::thread([&]() {
                    Sleep(100U);
                    winprobe::print("STAGE cancel: calling cancel_output from another thread");
                    cancellation_sent.store(true);
                    session->cancel_output();
                });
                const auto before = output.size();
                output += session->read_output(true, &eof, &carry);
                const bool after_cancellation = cancellation_sent.load();
                canceller.join();
                winprobe::print(
                    "STAGE cancel: blocking read returned eof=%d after_cancellation=%d bytes=%u",
                    eof,
                    after_cancellation,
                    static_cast<unsigned>(output.size() - before)
                );
                ok = after_cancellation && !eof && output.size() == before;
                break;
            }
            if (!eof)
                Sleep(2U);
        }
        if (!cancel) {
            phase = "ProcessSession::flush_carry";
            output += session->flush_carry(&carry);
            phase = "ProcessSession::has_exited";
            bool exited = session->has_exited(&code, &signal);
            while (!exited && GetTickCount() - start < 7000U) {
                Sleep(2U);
                exited = session->has_exited(&code, &signal);
            }
            if (exited) {
                phase = "ProcessSession::wait_for_exit";
                session->wait_for_exit(&code, &signal);
            }
            winprobe::print(
                "STAGE %s: eof=%d exited=%d code=%d signal=%d bytes=%u output:\n%s",
                name,
                eof,
                exited,
                code,
                signal,
                static_cast<unsigned>(output.size()),
                output.c_str()
            );
            ok = eof && exited && signal == 0 && code == (builtin || environment_socket ? 0 : 17);
            if (environment_socket)
                ok = ok && output.find("ENVIRONMENT-SOCKET-PASS") != std::string::npos;
            else if (builtin)
                ok = ok && output.find("BUILTIN-OUTPUT") != std::string::npos;
            else
                for (const auto marker :
                     {"WIN32-STDOUT", "WIN32-STDERR", "CRT-STDOUT", "CRT-STDERR"})
                    ok = ok && output.find(marker) != std::string::npos;
        }
    } catch (const std::exception& failure) {
        winprobe::exception(phase, failure);
    } catch (...) {
        winprobe::print("EXCEPTION operation=%s non-standard exception", phase);
    }
    if (canceller.joinable())
        canceller.join();
    if (session) {
        try {
            winprobe::print(
                "STAGE %s: cancel/close probe-owned I/O; stop root only if still running",
                name
            );
            session->cancel_output();
            int code = 0, signal = 0;
            if (!session->has_exited(&code, &signal))
                session->terminate();
            session->close_io();
        } catch (const std::exception& failure) {
            winprobe::exception("probe process cleanup", failure);
            ok = false;
        } catch (...) {
            winprobe::print("EXCEPTION operation=probe process cleanup non-standard exception");
            ok = false;
        }
    }
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--emit") == 0)
        return winprobe::emit();
    if (argc == 2 && std::strcmp(argv[1], "--environment-socket-child") == 0)
        return emit_environment_socket_result();
    if (argc == 2 && std::strcmp(argv[1], "--quiet") == 0) {
        winprobe::print("PROBE-READY");
        Sleep(5000U);
        return 17;
    }
    const char* selected = argc > 1 ? argv[1] : "all";
    const char* cases[] =
        {"env", "replay", "environment-socket", "builtin", "external", "blocking", "cancel"};
    bool known = std::strcmp(selected, "all") == 0;
    for (const auto name : cases)
        known = known || std::strcmp(selected, name) == 0;
    if (!known || argc > 3) {
        winprobe::print(
            "usage: nt31exec.exe "
            "[all|env|replay|environment-socket|builtin|external|blocking|cancel] [shell]"
        );
        return std::strcmp(selected, "--help") == 0 ? 0 : 2;
    }
    winprobe::Watchdog watchdog;
    try {
        char executable[MAX_PATH], workdir[MAX_PATH];
        const DWORD length = GetModuleFileNameA(nullptr, executable, sizeof(executable));
        if (!length) {
            winprobe::error("GetModuleFileNameA", GetLastError());
            return 1;
        }
        if (length >= sizeof(executable)) {
            winprobe::print(
                "FAIL executable path exceeds probe buffer size=%u",
                static_cast<unsigned>(sizeof(executable))
            );
            return 1;
        }
        const DWORD cwd_length = GetCurrentDirectoryA(sizeof(workdir), workdir);
        if (!cwd_length) {
            winprobe::error("GetCurrentDirectoryA", GetLastError());
            return 1;
        }
        if (cwd_length >= sizeof(workdir)) {
            winprobe::print(
                "FAIL workdir path exceeds probe buffer size=%u required=%lu",
                static_cast<unsigned>(sizeof(workdir)),
                cwd_length
            );
            return 1;
        }
        const auto shell = platform::resolve_default_shell(argc > 2 ? argv[2] : "");
        winprobe::print(
            "NT31 daemon backend probe version=0x%08lx shell=%s",
            GetVersion(),
            shell.c_str()
        );
        const char* system_root = std::getenv("SYSTEMROOT");
        winprobe::print("parent SYSTEMROOT=%s", system_root == nullptr ? "<missing>" : system_root);
        bool ok = true;
        for (const auto name : cases) {
            if (std::strcmp(selected, "all") != 0 && std::strcmp(selected, name) != 0)
                continue;
            bool passed = false;
            try {
                if (std::strcmp(name, "env") == 0)
                    passed = environment();
                else if (std::strcmp(name, "replay") == 0)
                    passed = replay();
                else
                    passed = process(name, executable, workdir, shell);
            } catch (const std::exception& failure) {
                winprobe::exception(name, failure);
            } catch (...) {
                winprobe::print("EXCEPTION case=%s non-standard exception", name);
            }
            winprobe::print("CASE %s: %s", name, passed ? "PASS" : "FAIL");
            ok = passed && ok;
        }
        winprobe::print("DONE backend probe: %s", ok ? "PASS" : "FAIL (see stages above)");
        return ok ? 0 : 1;
    } catch (const std::exception& failure) {
        winprobe::exception("probe setup", failure);
        return 1;
    }
}
