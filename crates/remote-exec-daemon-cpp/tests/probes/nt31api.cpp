// Standalone native checks: no daemon runtime, shell policy, replay or transport.
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "platform/win32_dynamic.h"
#include "winprobe.h"

namespace {

bool duplicate_parent_end(UniqueHandle* handle) {
    HANDLE duplicate = nullptr;
    if (!DuplicateHandle(
            GetCurrentProcess(),
            handle->get(),
            GetCurrentProcess(),
            &duplicate,
            0U,
            FALSE,
            DUPLICATE_SAME_ACCESS
        )) {
        winprobe::error("DuplicateHandle(parent end)", GetLastError());
        return false;
    }
    handle->reset(duplicate);
    return true;
}

bool anonymous_pipe(UniqueHandle* read, UniqueHandle* write) {
    SECURITY_ATTRIBUTES attributes = {sizeof(attributes), nullptr, TRUE};
    HANDLE input = nullptr, output = nullptr;
    if (!CreatePipe(&input, &output, &attributes, 4096U)) {
        winprobe::error("CreatePipe", GetLastError());
        return false;
    }
    read->reset(input);
    write->reset(output);
    return true;
}

void inventory() {
    const DWORD version = GetVersion();
    winprobe::print(
        "GetVersion=0x%08lx major=%lu minor=%lu build=%lu",
        version,
        version & 255U,
        (version >> 8U) & 255U,
        version >> 16U
    );
    const HMODULE kernel = GetModuleHandleA("kernel32.dll");
    const char* names[] = {
        "CreateProcessA",
        "CreateProcessW",
        "CreatePipe",
        "CreateNamedPipeA",
        "ConnectNamedPipe",
        "PeekNamedPipe",
        "GetOverlappedResult",
        "CancelIo",
        "CancelIoEx",
        "CancelSynchronousIo",
        "SearchPathA",
        "SearchPathW",
        "GetEnvironmentStrings",
        "GetEnvironmentStringsA",
        "GetEnvironmentStringsW",
        "FreeEnvironmentStrings",
        "FreeEnvironmentStringsA",
        "FreeEnvironmentStringsW"
    };
    for (const auto name : names) {
        const auto address = GetProcAddress(kernel, name);
        const DWORD error = address ? 0U : GetLastError();
        winprobe::print("API %s=%s lookup_error=%lu", name, address ? "present" : "MISSING", error);
    }
    const HMODULE nt = GetModuleHandleA("ntdll.dll");
    winprobe::print(
        "API NtCancelIoFile=%s",
        nt && GetProcAddress(nt, "NtCancelIoFile") ? "present" : "MISSING"
    );
}

enum class PipeCheck { Read, CancelWin32, CancelNative, NativeAfterCompletion };

DWORD WINAPI request_cancellation(void* event) {
    Sleep(50U);
    winprobe::bootstrap("STAGE owner thread: signaling reader cancellation event\r\n");
    return SetEvent(static_cast<HANDLE>(event)) ? 0U : GetLastError();
}

bool named_pipe(PipeCheck check) {
    const bool cancellation = check != PipeCheck::Read;
    winprobe::print(
        "STAGE named pipe: %s",
        check == PipeCheck::NativeAfterCompletion ? "NtCancelIoFile after data completion"
        : check == PipeCheck::CancelNative ? "NtCancelIoFile after cross-thread cancellation event"
        : cancellation                     ? "CancelIo with writer still open"
                                           : "read output"
    );
    char name[80];
    std::snprintf(name, sizeof(name), "\\\\.\\pipe\\rexprobe-%lu", GetCurrentProcessId());
    UniqueHandle reader(CreateNamedPipeA(
        name,
        PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_WAIT,
        1U,
        4096U,
        4096U,
        0U,
        nullptr
    ));
    if (!reader.valid()) {
        winprobe::error("CreateNamedPipeA", GetLastError());
        return false;
    }
    SECURITY_ATTRIBUTES attributes = {sizeof(attributes), nullptr, TRUE};
    UniqueHandle writer(CreateFileA(
        name,
        GENERIC_WRITE,
        0U,
        &attributes,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    ));
    if (!writer.valid()) {
        winprobe::error("CreateFileA(named writer)", GetLastError());
        return false;
    }
    UniqueHandle event(CreateEventA(nullptr, TRUE, FALSE, nullptr));
    if (!event.valid()) {
        winprobe::error("CreateEventA(pipe)", GetLastError());
        return false;
    }
    OVERLAPPED operation = {};
    operation.hEvent = event.get();
    const BOOL connected = ConnectNamedPipe(reader.get(), &operation);
    const DWORD connection_error = connected ? 0U : GetLastError();
    winprobe::print("ConnectNamedPipe ok=%d error=%lu", connected, connection_error);
    if (!connected && connection_error != ERROR_PIPE_CONNECTED) {
        winprobe::error("ConnectNamedPipe", connection_error);
        // No stack-backed OVERLAPPED may outlive the probe on a pending connect.
        ExitProcess(2U);
    }
    if (!duplicate_parent_end(&reader))
        return false;
    ResetEvent(event.get());
    const char marker[] = "NAMED-PIPE-OUTPUT";
    char bytes[128] = {};
    DWORD received = 0U;
    const BOOL read = ReadFile(reader.get(), bytes, sizeof(bytes), &received, &operation);
    const DWORD read_error = read ? 0U : GetLastError();
    winprobe::print("ReadFile(empty overlapped pipe) ok=%d error=%lu", read, read_error);
    if (read || read_error != ERROR_IO_PENDING) {
        if (!read)
            winprobe::error("ReadFile(named pipe)", read_error);
        return false;
    }
    DWORD before_bytes = 0U;
    const BOOL before = GetOverlappedResult(reader.get(), &operation, &before_bytes, FALSE);
    const DWORD before_error = before ? 0U : GetLastError();
    winprobe::print(
        "GetOverlappedResult(pending, FALSE) ok=%d bytes=%lu error=%lu",
        before,
        before_bytes,
        before_error
    );
    if (cancellation) {
        bool present = false, cancelled = false;
        if (check == PipeCheck::CancelNative || check == PipeCheck::NativeAfterCompletion) {
            struct IoStatusBlock {
                LONG status;
                ULONG_PTR information;
            };
            typedef LONG(NTAPI * NtCancelIoFileFn)(HANDLE, IoStatusBlock*);
            const HMODULE nt = GetModuleHandleA("ntdll.dll");
            const auto cancel = nt ? remote_exec_win32::proc_address_as<NtCancelIoFileFn>(
                                         GetProcAddress(nt, "NtCancelIoFile")
                                     )
                                   : nullptr;
            present = cancel != nullptr;
            if (cancel) {
                if (check == PipeCheck::NativeAfterCompletion) {
                    DWORD written = 0U;
                    if (!WriteFile(writer.get(), marker, sizeof(marker) - 1U, &written, nullptr)) {
                        winprobe::error("WriteFile(before cancellation)", GetLastError());
                        ExitProcess(3U);
                    }
                    if (WaitForSingleObject(event.get(), 3000U) != WAIT_OBJECT_0) {
                        winprobe::print("FAIL data completion event did not signal");
                        ExitProcess(3U);
                    }
                    DWORD completed_bytes = 0U;
                    const BOOL ready =
                        GetOverlappedResult(reader.get(), &operation, &completed_bytes, FALSE);
                    const DWORD ready_error = ready ? 0U : GetLastError();
                    winprobe::print(
                        "GetOverlappedResult(data ready, FALSE) ok=%d bytes=%lu error=%lu",
                        ready,
                        completed_bytes,
                        ready_error
                    );
                } else {
                    UniqueHandle request(CreateEventA(nullptr, TRUE, FALSE, nullptr));
                    if (!request.valid()) {
                        winprobe::error("CreateEventA(cancel request)", GetLastError());
                        ExitProcess(3U);
                    }
                    DWORD thread_id = 0U;
                    UniqueHandle owner(CreateThread(
                        nullptr,
                        0U,
                        request_cancellation,
                        request.get(),
                        0U,
                        &thread_id
                    ));
                    if (!owner.valid()) {
                        winprobe::error("CreateThread(cancel owner)", GetLastError());
                        ExitProcess(3U);
                    }
                    HANDLE events[] = {request.get(), event.get()};
                    const DWORD selected = WaitForMultipleObjects(2U, events, FALSE, 3000U);
                    const DWORD wait_error = selected == WAIT_FAILED ? GetLastError() : 0U;
                    winprobe::print(
                        "WaitForMultipleObjects(cancel, read) result=%lu error=%lu "
                        "owner_thread=%lu reader_thread=%lu",
                        selected,
                        wait_error,
                        thread_id,
                        GetCurrentThreadId()
                    );
                    if (WaitForSingleObject(owner.get(), 3000U) != WAIT_OBJECT_0
                        || selected != WAIT_OBJECT_0) {
                        winprobe::print("FAIL cancellation request was not observed");
                        ExitProcess(3U);
                    }
                }
                IoStatusBlock result = {0x7fffffffL, 0U};
                winprobe::print(
                    "calling NtCancelIoFile from read-initiating thread=%lu",
                    GetCurrentThreadId()
                );
                const LONG status = cancel(reader.get(), &result);
                cancelled = status >= 0;
                winprobe::print(
                    "NtCancelIoFile status=0x%08lx iosb.status=0x%08lx information=%lu",
                    static_cast<unsigned long>(status),
                    static_cast<unsigned long>(result.status),
                    static_cast<unsigned long>(result.information)
                );
            } else
                winprobe::print("NtCancelIoFile is MISSING");
        } else {
            typedef BOOL(WINAPI * CancelIoFn)(HANDLE);
            const auto cancel = remote_exec_win32::proc_address_as<CancelIoFn>(
                GetProcAddress(GetModuleHandleA("kernel32.dll"), "CancelIo")
            );
            present = cancel != nullptr;
            const BOOL ok = cancel ? cancel(reader.get()) : FALSE;
            const DWORD cancellation_error = cancel && !ok ? GetLastError() : 0U;
            cancelled = ok != FALSE;
            winprobe::print("CancelIo present=%d ok=%d error=%lu", present, ok, cancellation_error);
        }
        const bool completed_while_open =
            present && WaitForSingleObject(event.get(), 3000U) == WAIT_OBJECT_0;
        winprobe::print("read completed while writer remained open=%d", completed_while_open);
        // Only fallback cleanup closes the writer; that EOF cannot prove cancellation.
        if (!completed_while_open)
            writer.reset();
        if (WaitForSingleObject(event.get(), 3000U) != WAIT_OBJECT_0) {
            winprobe::print("FAIL pending read did not end after writer close");
            ExitProcess(3U);
        }
        const BOOL completed = GetOverlappedResult(reader.get(), &operation, &received, FALSE);
        const DWORD completion_error = completed ? 0U : GetLastError();
        winprobe::print(
            "cancel completion ok=%d bytes=%lu error=%lu",
            completed,
            received,
            completion_error
        );
        if (check == PipeCheck::NativeAfterCompletion)
            return present && cancelled && completed_while_open && completed
                   && received == sizeof(marker) - 1U && std::memcmp(bytes, marker, received) == 0;
        return present ? cancelled && completed_while_open && !completed
                             && completion_error == ERROR_OPERATION_ABORTED
                       : check == PipeCheck::CancelWin32 && !completed
                             && completion_error == ERROR_BROKEN_PIPE;
    }
    DWORD written = 0U;
    const BOOL wrote = WriteFile(writer.get(), marker, sizeof(marker) - 1U, &written, nullptr);
    const DWORD write_error = wrote ? 0U : GetLastError();
    winprobe::print(
        "WriteFile(named pipe) ok=%d written=%lu error=%lu",
        wrote,
        written,
        write_error
    );
    // End the writer so even an unsupported read implementation cannot wait forever.
    writer.reset();
    if (WaitForSingleObject(event.get(), 3000U) != WAIT_OBJECT_0) {
        winprobe::print("FAIL overlapped read event did not signal after writer close");
        ExitProcess(3U);
    }
    const BOOL completed = GetOverlappedResult(reader.get(), &operation, &received, FALSE);
    const DWORD completion_error = completed ? 0U : GetLastError();
    winprobe::print(
        "GetOverlappedResult ok=%d bytes=%lu error=%lu",
        completed,
        received,
        completion_error
    );
    if (!completed) {
        winprobe::error("GetOverlappedResult", completion_error);
        return false;
    }
    winprobe::print("named pipe bytes: %.*s", static_cast<int>(received), bytes);
    return wrote && received == sizeof(marker) - 1U && std::memcmp(bytes, marker, received) == 0;
}

bool child(
    const char* executable,
    bool unicode,
    DWORD flags,
    bool explicit_application,
    const std::string& arguments = "--emit",
    DWORD expected_exit = 17U,
    const char* expected_marker = nullptr,
    bool quote_argv0 = true
) {
    winprobe::print(
        "STAGE CreateProcess%s flags=0x%08lx explicit_application=%d using anonymous stdout/stderr",
        unicode ? "W" : "A",
        flags,
        explicit_application
    );
    UniqueHandle output_read, output_write, input_read, input_write;
    if (!anonymous_pipe(&output_read, &output_write) || !anonymous_pipe(&input_read, &input_write)
        || !duplicate_parent_end(&output_read) || !duplicate_parent_end(&input_write))
        return false;
    const std::string command =
        (quote_argv0 ? std::string("\"") + executable + "\"" : std::string(executable)) + " "
        + arguments;
    winprobe::print(
        "application=%s command_line=%s",
        explicit_application ? executable : "<NULL>",
        command.c_str()
    );
    PROCESS_INFORMATION process = {};
    BOOL created;
    if (unicode) {
        STARTUPINFOW startup = {};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input_read.get();
        startup.hStdOutput = startup.hStdError = output_write.get();
        const int count = MultiByteToWideChar(CP_ACP, 0U, command.c_str(), -1, nullptr, 0);
        if (count <= 0) {
            winprobe::error("MultiByteToWideChar(command)", GetLastError());
            return false;
        }
        std::vector<wchar_t> line(static_cast<std::size_t>(count));
        if (!MultiByteToWideChar(CP_ACP, 0U, command.c_str(), -1, line.data(), count)) {
            winprobe::error("MultiByteToWideChar(command contents)", GetLastError());
            return false;
        }
        wchar_t application[MAX_PATH];
        if (!MultiByteToWideChar(CP_ACP, 0U, executable, -1, application, MAX_PATH)) {
            winprobe::error("MultiByteToWideChar(application)", GetLastError());
            return false;
        }
        created = CreateProcessW(
            explicit_application ? application : nullptr,
            line.data(),
            nullptr,
            nullptr,
            TRUE,
            flags,
            nullptr,
            nullptr,
            &startup,
            &process
        );
    } else {
        STARTUPINFOA startup = {};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input_read.get();
        startup.hStdOutput = startup.hStdError = output_write.get();
        std::vector<char> line(command.begin(), command.end());
        line.push_back('\0');
        created = CreateProcessA(
            explicit_application ? executable : nullptr,
            line.data(),
            nullptr,
            nullptr,
            TRUE,
            flags,
            nullptr,
            nullptr,
            &startup,
            &process
        );
    }
    const DWORD creation_error = created ? 0U : GetLastError();
    output_write.reset();
    input_read.reset();
    input_write.reset();
    if (!created) {
        winprobe::error(unicode ? "CreateProcessW" : "CreateProcessA", creation_error);
        return false;
    }
    UniqueHandle handle(process.hProcess), thread(process.hThread);
    winprobe::print("child pid=%lu", process.dwProcessId);
    std::string output;
    const DWORD started = GetTickCount();
    for (;;) {
        const DWORD state = WaitForSingleObject(handle.get(), 0U);
        if (state == WAIT_FAILED) {
            winprobe::error("WaitForSingleObject(child)", GetLastError());
            return false;
        }
        DWORD available = 0U;
        const BOOL peek =
            PeekNamedPipe(output_read.get(), nullptr, 0U, nullptr, &available, nullptr);
        const DWORD peek_error = peek ? 0U : GetLastError();
        if (!peek && peek_error != ERROR_BROKEN_PIPE) {
            winprobe::error("PeekNamedPipe(child output)", peek_error);
            TerminateProcess(handle.get(), 124U);
            WaitForSingleObject(handle.get(), 3000U);
            return false;
        }
        if (peek && available) {
            char bytes[1024];
            DWORD received = 0U;
            if (!ReadFile(
                    output_read.get(),
                    bytes,
                    std::min<DWORD>(available, sizeof(bytes)),
                    &received,
                    nullptr
                )) {
                winprobe::error("ReadFile(child output)", GetLastError());
                TerminateProcess(handle.get(), 124U);
                WaitForSingleObject(handle.get(), 3000U);
                return false;
            }
            output.append(bytes, received);
        }
        if (state == WAIT_OBJECT_0 && !available)
            break;
        if (GetTickCount() - started >= 5000U) {
            winprobe::print(
                "FAIL child did not finish in 5 seconds; terminating this probe child; output:\n%s",
                output.c_str()
            );
            TerminateProcess(handle.get(), 124U);
            WaitForSingleObject(handle.get(), 3000U);
            return false;
        }
        if (!available)
            Sleep(10U);
    }
    DWORD exit = 0U;
    if (!GetExitCodeProcess(handle.get(), &exit)) {
        winprobe::error("GetExitCodeProcess", GetLastError());
        return false;
    }
    winprobe::print(
        "child exit=%lu bytes=%u output:\n%s",
        exit,
        static_cast<unsigned>(output.size()),
        output.c_str()
    );
    if (expected_marker)
        return exit == expected_exit && output.find(expected_marker) != std::string::npos;
    return exit == expected_exit && output.find("WIN32-STDOUT") != std::string::npos
           && output.find("WIN32-STDERR") != std::string::npos
           && output.find("CRT-STDOUT") != std::string::npos
           && output.find("CRT-STDERR") != std::string::npos;
}

std::string search_shell(const char* name, bool unicode) {
    winprobe::print(
        "STAGE SearchPath%s name=%s extension=%s",
        unicode ? "W" : "A",
        name,
        std::strcmp(name, "cmd") == 0 ? ".exe" : "<NULL>"
    );
    const HMODULE kernel = GetModuleHandleA("kernel32.dll");
    char result[MAX_PATH * 4];
    DWORD length = 0U;
    if (unicode) {
        typedef DWORD(WINAPI * SearchFn)(LPCWSTR, LPCWSTR, LPCWSTR, DWORD, LPWSTR, LPWSTR*);
        const auto search =
            remote_exec_win32::proc_address_as<SearchFn>(GetProcAddress(kernel, "SearchPathW"));
        if (!search) {
            winprobe::error("GetProcAddress(SearchPathW)", GetLastError());
            return "";
        }
        const std::wstring input(name, name + std::strlen(name));
        wchar_t wide[MAX_PATH], *part = nullptr;
        length = search(
            nullptr,
            input.c_str(),
            std::strcmp(name, "cmd") == 0 ? L".exe" : nullptr,
            MAX_PATH,
            wide,
            &part
        );
        const DWORD error = length ? 0U : GetLastError();
        winprobe::print(
            "SearchPathW length=%lu error=%lu file_part_present=%d",
            length,
            error,
            part != nullptr
        );
        if (!length || length >= MAX_PATH)
            return "";
        if (!WideCharToMultiByte(CP_ACP, 0U, wide, -1, result, sizeof(result), nullptr, nullptr)) {
            winprobe::error("WideCharToMultiByte(SearchPath result)", GetLastError());
            return "";
        }
    } else {
        typedef DWORD(WINAPI * SearchFn)(LPCSTR, LPCSTR, LPCSTR, DWORD, LPSTR, LPSTR*);
        const auto search =
            remote_exec_win32::proc_address_as<SearchFn>(GetProcAddress(kernel, "SearchPathA"));
        if (!search) {
            winprobe::error("GetProcAddress(SearchPathA)", GetLastError());
            return "";
        }
        char* part = nullptr;
        length = search(
            nullptr,
            name,
            std::strcmp(name, "cmd") == 0 ? ".exe" : nullptr,
            sizeof(result),
            result,
            &part
        );
        const DWORD error = length ? 0U : GetLastError();
        winprobe::print(
            "SearchPathA length=%lu error=%lu file_part_present=%d",
            length,
            error,
            part != nullptr
        );
        if (!length || length >= sizeof(result))
            return "";
    }
    winprobe::print("SearchPath%s resolved=%s", unicode ? "W" : "A", result);
    return result;
}

bool shell_checks(const char* executable) {
    const auto ansi = search_shell("cmd.exe", false);
    const auto wide = search_shell("cmd.exe", true);
    const auto ansi_extension = search_shell("cmd", false);
    const auto wide_extension = search_shell("cmd", true);
    bool ok = !ansi.empty() && !wide.empty() && !ansi_extension.empty() && !wide_extension.empty();
    const auto shell = wide.empty() ? ansi : wide;
    if (shell.empty())
        return false;
    const char* marker = "SHELL-BUILTIN";
    const auto run = [&](const std::string& arguments, DWORD expected_exit, const char* expected) {
        const bool passed = child(
            shell.c_str(),
            true,
            CREATE_NO_WINDOW,
            true,
            arguments,
            expected_exit,
            expected,
            false
        );
        winprobe::print("CASE cmd arguments=%s: %s", arguments.c_str(), passed ? "PASS" : "FAIL");
        ok = passed && ok;
    };
    run("/C echo SHELL-BUILTIN", 0U, marker);
    run(std::string("/C ") + executable + " --emit", 17U, nullptr);
    run(std::string("/C \"") + executable + "\" --emit", 17U, nullptr);
    const char* options[] = {"/C", "/D /C", "/S /C", "/D /S /C"};
    for (const auto option : options) {
        run(std::string(option) + " \"echo SHELL-BUILTIN\"", 0U, marker);
        run(std::string(option) + " \"\"" + executable + "\" --emit\"", 17U, nullptr);
    }
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--emit") == 0)
        return winprobe::emit();
    const bool remaining = argc == 2 && std::strcmp(argv[1], "--remaining") == 0;
    if (argc > 1 && !remaining) {
        winprobe::print("usage: nt31api.exe [--remaining]");
        return 2;
    }
    winprobe::Watchdog watchdog;
    winprobe::print(
        "NT31 native API/pipe/process probe v4; cancellation completion, path lookup and cmd syntax"
    );
    inventory();
    char executable[MAX_PATH];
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
    const DWORD attributes = GetFileAttributesA(executable);
    const DWORD path_error = attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0U;
    winprobe::print(
        "self path=%s length=%lu attributes=0x%08lx lookup_error=%lu",
        executable,
        length,
        attributes,
        path_error
    );
    bool ok = true;
    if (!remaining) {
        ok = named_pipe(PipeCheck::Read);
        ok = named_pipe(PipeCheck::CancelWin32) && ok;
    }
    const bool native_cancel = named_pipe(PipeCheck::CancelNative);
    winprobe::print("CASE NtCancelIoFile: %s", native_cancel ? "PASS" : "FAIL");
    ok = native_cancel && ok;
    const bool completed_cancel = named_pipe(PipeCheck::NativeAfterCompletion);
    winprobe::print(
        "CASE completed read survives NtCancelIoFile: %s",
        completed_cancel ? "PASS" : "FAIL"
    );
    ok = completed_cancel && ok;
    if (!remaining)
        for (const bool unicode : {false, true})
            for (const DWORD flags : {0UL, static_cast<DWORD>(CREATE_NO_WINDOW)})
                for (const bool explicit_application : {false, true}) {
                    const bool passed = child(executable, unicode, flags, explicit_application);
                    winprobe::print(
                        "CASE CreateProcess%s flags=0x%08lx explicit_application=%d: %s",
                        unicode ? "W" : "A",
                        flags,
                        explicit_application,
                        passed ? "PASS" : "FAIL"
                    );
                    ok = passed && ok;
                }
    ok = shell_checks(executable) && ok;
    winprobe::print("DONE native probe: %s", ok ? "PASS" : "FAIL (see stages above)");
    return ok ? 0 : 1;
}
