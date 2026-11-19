#ifdef _WIN32

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>

#ifdef REMOTE_EXEC_CPP_HAS_WINPTY
#include "winpty.h"
#endif

#include "core/logging.h"
#include "core/shell_policy_internal.h"
#include "core/state_lock.h"
#include "core/text_utils.h"
#include "exec/console_output.h"
#include "exec/process_environment.h"
#include "exec/process_session.h"
#include "exec/utf8_stream_decode.h"
#include "exec/winpty_output_filter.h"
#include "platform/basic_mutex.h"
#include "platform/deadline.h"
#include "platform/platform.h"
#include "platform/win32_dynamic.h"
#include "platform/win32_error.h"
#include "platform/win32_native_string.h"
#include "platform/win32_process_tree.h"
#include "platform/win32_scoped.h"
#include "platform/win32_utf8.h"
#include "win32_pipe_io.h"

namespace {

const unsigned long WINDOWS_PIPE_READ_POLL_MS = 25UL;

using platform_detail::is_windows_cmd_family;
using platform_detail::is_windows_command_family;
using platform_detail::shell_basename_lower;

template <typename String> typename String::value_type ascii_env_char(char value) {
    return static_cast<typename String::value_type>(static_cast<unsigned char>(value));
}

template <typename String>
typename String::value_type ascii_env_upper(typename String::value_type value) {
    const typename String::value_type lower_a = ascii_env_char<String>('a');
    const typename String::value_type lower_z = ascii_env_char<String>('z');
    if (value >= lower_a && value <= lower_z) {
        return value - lower_a + ascii_env_char<String>('A');
    }
    return value;
}

template <typename String> String ascii_env_string(const char* value) {
    String result;
    while (value != nullptr && *value != '\0') {
        result.push_back(ascii_env_char<String>(*value));
        ++value;
    }
    return result;
}

template <typename String> bool environment_key_matches(const String& entry, const String& key) {
    if (entry.size() <= key.size() || entry[key.size()] != ascii_env_char<String>('=')) {
        return false;
    }
    for (std::size_t i = 0; i < key.size(); ++i) {
        if (ascii_env_upper<String>(entry[i]) != ascii_env_upper<String>(key[i])) {
            return false;
        }
    }
    return true;
}

template <typename String> bool environment_entry_less(const String& left, const String& right) {
    const std::size_t shared = std::min(left.size(), right.size());
    for (std::size_t i = 0; i < shared; ++i) {
        const typename String::value_type left_ch = ascii_env_upper<String>(left[i]);
        const typename String::value_type right_ch = ascii_env_upper<String>(right[i]);
        if (left_ch != right_ch) {
            return left_ch < right_ch;
        }
    }
    return left.size() < right.size();
}

template <typename String>
std::vector<typename String::value_type> environment_block_with_overrides(
    const typename String::value_type* inherited,
    const std::vector<ProcessEnvironmentPair>& overrides
) {
    std::vector<String> entries;
    std::vector<String> override_keys;
    std::vector<String> override_entries;
    override_keys.reserve(overrides.size());
    override_entries.reserve(overrides.size());
    for (std::size_t i = 0; i < overrides.size(); ++i) {
        const String key = ascii_env_string<String>(overrides[i].first.c_str());
        override_keys.push_back(key);
        override_entries.push_back(
            key + ascii_env_string<String>("=")
            + ascii_env_string<String>(overrides[i].second.c_str())
        );
    }
    for (const typename String::value_type* current = inherited;
         current != nullptr && *current != 0;) {
        const String entry(current);
        bool overridden = false;
        for (std::size_t i = 0; i < override_keys.size(); ++i) {
            if (environment_key_matches(entry, override_keys[i])) {
                overridden = true;
                break;
            }
        }
        if (!overridden) {
            entries.push_back(entry);
        }
        current += entry.size() + 1U;
    }
    entries.insert(entries.end(), override_entries.begin(), override_entries.end());
    std::sort(entries.begin(), entries.end(), environment_entry_less<String>);

    std::vector<typename String::value_type> block;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        block.insert(block.end(), entries[i].begin(), entries[i].end());
        block.push_back(0);
    }
    block.push_back(0);
    if (entries.empty()) {
        block.push_back(0);
    }
    return block;
}

std::vector<ProcessEnvironmentPair> windows_process_environment_overrides(bool set_chere_invoking) {
    const std::vector<ProcessEnvironmentPair> locale_pairs = {
        std::make_pair("LANG", "C.UTF-8"),
        std::make_pair("LC_CTYPE", "C.UTF-8"),
        std::make_pair("LC_ALL", "C.UTF-8"),
    };
    std::vector<ProcessEnvironmentPair> overrides =
        normalized_process_environment_pairs(locale_pairs);
    if (set_chere_invoking) {
        overrides.push_back(std::make_pair("CHERE_INVOKING", "1"));
    }
    return overrides;
}

struct NativeEnvironmentBlock {
    std::vector<remote_exec_win32::NativeChar> data;
    DWORD creation_flags;
};

NativeEnvironmentBlock native_environment_block(bool set_chere_invoking) {
    const std::vector<remote_exec_win32::NativeChar> inherited =
        remote_exec_win32::environment_strings_block_native();
    NativeEnvironmentBlock result;
    result.data = environment_block_with_overrides<remote_exec_win32::NativeString>(
        inherited.data(),
        windows_process_environment_overrides(set_chere_invoking)
    );
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    result.creation_flags = 0;
#else
    result.creation_flags = CREATE_UNICODE_ENVIRONMENT;
#endif
    return result;
}

#ifdef REMOTE_EXEC_CPP_HAS_WINPTY
std::vector<wchar_t> wide_environment_block(bool set_chere_invoking) {
    wchar_t* inherited = GetEnvironmentStringsW();
    if (inherited == nullptr) {
        throw std::runtime_error(last_error_message("GetEnvironmentStringsW"));
    }
    std::vector<wchar_t> result;
    try {
        result = environment_block_with_overrides<std::wstring>(
            inherited,
            windows_process_environment_overrides(set_chere_invoking)
        );
    } catch (...) {
        FreeEnvironmentStringsW(inherited);
        throw;
    }
    FreeEnvironmentStringsW(inherited);
    return result;
}
#endif

std::string windows_quote_arg(const std::string& arg) {
    if (arg.empty()) {
        return "\"\"";
    }

    bool needs_quotes = false;
    for (std::size_t i = 0; i < arg.size(); ++i) {
        if (arg[i] == ' ' || arg[i] == '\t' || arg[i] == '"') {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) {
        return arg;
    }

    std::string quoted = "\"";
    std::size_t backslashes = 0;
    for (std::size_t i = 0; i < arg.size(); ++i) {
        const char ch = arg[i];
        if (ch == '\\') {
            ++backslashes;
            continue;
        }
        if (ch == '"') {
            quoted.append(backslashes * 2U + 1U, '\\');
            quoted.push_back('"');
            backslashes = 0;
            continue;
        }
        quoted.append(backslashes, '\\');
        backslashes = 0;
        quoted.push_back(ch);
    }
    quoted.append(backslashes * 2U, '\\');
    quoted.push_back('"');
    return quoted;
}

std::string command_line_from_argv(const std::vector<std::string>& argv) {
    std::ostringstream out;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        if (i != 0) {
            out << ' ';
        }
        out << windows_quote_arg(argv[i]);
    }
    return out.str();
}

std::string windows_process_command_line(
    const std::string& command,
    const std::string& shell,
    bool login
) {
    const std::string lower = shell_basename_lower(shell);
    if (!is_windows_cmd_family(lower) && !is_windows_command_family(lower)) {
        return command_line_from_argv(platform::shell_argv(shell, login, command));
    }

    std::ostringstream out;
    out << windows_quote_arg(shell);
    if (!login && is_windows_cmd_family(lower)) {
        out << " /D";
    }
    if (is_windows_cmd_family(lower)) {
        out << " /S /C \"" << command << '"';
    } else {
        out << " /C";
        if (!command.empty()) {
            out << ' ' << command;
        }
    }
    return out.str();
}

struct PipePair {
    UniqueHandle read_end;
    UniqueHandle write_end;
};

PipePair create_pipe_pair(const char* label) {
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    sa.bInheritHandle = TRUE;

    HANDLE read_end = nullptr;
    HANDLE write_end = nullptr;
    if (CreatePipe(&read_end, &write_end, &sa, 0) == 0) {
        throw std::runtime_error(last_error_message(label));
    }

    PipePair pair;
    pair.read_end.reset(read_end);
    pair.write_end.reset(write_end);
    return pair;
}

bool needs_pipe_eof_fallback();

PipePair create_output_pipe_pair() {
    // Win9x has no named-pipe server. Its existing EOF fallback keeps the
    // anonymous pipe path; every NT version we support can wait on overlapped I/O.
    if (needs_pipe_eof_fallback())
        return create_pipe_pair("CreatePipe(stdout)");
    // Resolve NT-only server APIs lazily so the same binary still starts on
    // Win9x, where this branch is never used.
    typedef HANDLE(WINAPI * CreateNamedPipeFn)(
        LPCSTR,
        DWORD,
        DWORD,
        DWORD,
        DWORD,
        DWORD,
        DWORD,
        LPSECURITY_ATTRIBUTES
    );
    typedef BOOL(WINAPI * ConnectNamedPipeFn)(HANDLE, LPOVERLAPPED);
    const auto kernel = GetModuleHandleA("kernel32.dll");
    const auto create_named_pipe = remote_exec_win32::proc_address_as<CreateNamedPipeFn>(
        GetProcAddress(kernel, "CreateNamedPipeA")
    );
    const auto connect_named_pipe = remote_exec_win32::proc_address_as<ConnectNamedPipeFn>(
        GetProcAddress(kernel, "ConnectNamedPipe")
    );
    if (!create_named_pipe || !connect_named_pipe)
        throw std::runtime_error("NT output pipe APIs are unavailable");
    const std::string name = "\\\\.\\pipe\\remote-exec-output-" + generate_uuid();
    PipePair pair;
    pair.read_end.reset(create_named_pipe(
        name.c_str(),
        PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1U,
        4096U,
        4096U,
        0U,
        nullptr
    ));
    if (!pair.read_end.valid())
        throw std::runtime_error(last_error_message("CreateNamedPipe(stdout)"));
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    pair.write_end.reset(CreateFileA(
        name.c_str(),
        GENERIC_WRITE,
        0U,
        &sa,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    ));
    if (!pair.write_end.valid())
        throw std::runtime_error(last_error_message("CreateFile(stdout writer)"));
    // The client already connected. Complete server connection before its first
    // read; do not publish an inheritable daemon-side read handle.
    OVERLAPPED connection = {};
    UniqueHandle connected(CreateEvent(nullptr, TRUE, FALSE, nullptr));
    if (!connected.valid())
        throw std::runtime_error(last_error_message("CreateEvent(stdout connect)"));
    connection.hEvent = connected.get();
    if (!connect_named_pipe(pair.read_end.get(), &connection)) {
        const DWORD error = GetLastError();
        if (error == ERROR_IO_PENDING) {
            DWORD ignored = 0U;
            if (!GetOverlappedResult(pair.read_end.get(), &connection, &ignored, TRUE))
                throw std::runtime_error(last_error_message("ConnectNamedPipe(stdout)"));
        } else if (error != ERROR_PIPE_CONNECTED)
            throw std::runtime_error(last_error_message("ConnectNamedPipe(stdout)"));
    }
    return pair;
}

// This object and its buffer belong to the actual output reader. Cancellation
// only signals an event; the initiating thread cancels and collects its own I/O
// before it returns, using APIs available on NT 3.51 and later.
class CancellablePipeReader {
public:
    CancellablePipeReader()
        : ready_(CreateEvent(nullptr, TRUE, FALSE, nullptr)),
          cancelled_(CreateEvent(nullptr, TRUE, FALSE, nullptr)) {
        if (!ready_.valid() || !cancelled_.valid())
            throw std::runtime_error(last_error_message("CreateEvent(exec output)"));
        cancel_io_ = remote_exec_win32::proc_address_as<CancelIoFn>(
            GetProcAddress(GetModuleHandleA("kernel32.dll"), "CancelIo")
        );
        operation_.hEvent = ready_.get();
    }
    void cancel() { SetEvent(cancelled_.get()); }
    void finish(HANDLE pipe) {
        cancel();
        finish_cancel(pipe);
    }
    bool cancelled() const { return WaitForSingleObject(cancelled_.get(), 0U) == WAIT_OBJECT_0; }
    HANDLE cancellation_event() const { return cancelled_.get(); }
    std::string read(HANDLE pipe, DWORD timeout, bool* eof) {
        *eof = false;
        if (!cancel_io_)
            throw std::runtime_error("overlapped output cancellation is unavailable");
        if (cancelled()) {
            return finish_cancel(pipe);
        }
        if (!pending_) {
            ResetEvent(ready_.get());
            DWORD received = 0U;
            if (ReadFile(pipe, buffer_, sizeof(buffer_), &received, &operation_)) {
                *eof = received == 0U;
                return std::string(buffer_, received);
            }
            const DWORD error = GetLastError();
            if (is_win32_pipe_closed_error(error)) {
                *eof = true;
                return "";
            }
            if (error != ERROR_IO_PENDING)
                throw std::runtime_error(last_error_message("ReadFile(exec output)"));
            pending_ = true;
        }
        HANDLE events[] = {cancelled_.get(), ready_.get()};
        const DWORD ready = WaitForMultipleObjects(2U, events, FALSE, timeout);
        if (ready == WAIT_TIMEOUT)
            return "";
        if (ready == WAIT_OBJECT_0) {
            return finish_cancel(pipe);
        }
        if (ready != WAIT_OBJECT_0 + 1U) {
            finish_cancel(pipe);
            throw std::runtime_error(last_error_message("WaitForMultipleObjects(exec output)"));
        }
        DWORD received = 0U;
        const BOOL completed = GetOverlappedResult(pipe, &operation_, &received, FALSE);
        pending_ = false;
        if (!completed) {
            const DWORD error = GetLastError();
            if (is_win32_pipe_closed_error(error)) {
                *eof = true;
                return "";
            }
            throw std::runtime_error(last_error_message("GetOverlappedResult(exec output)"));
        }
        *eof = received == 0U;
        return std::string(buffer_, received);
    }

private:
    std::string finish_cancel(HANDLE pipe) {
        if (!pending_)
            return "";
        // A read may have succeeded before cancellation won the event wait.
        // Collect its actual result rather than throwing those bytes away.
        DWORD received = 0U;
        BOOL completed = GetOverlappedResult(pipe, &operation_, &received, FALSE);
        if (!completed && GetLastError() == ERROR_IO_INCOMPLETE) {
            cancel_io_(pipe);
            completed = GetOverlappedResult(pipe, &operation_, &received, TRUE);
        }
        pending_ = false;
        return completed ? std::string(buffer_, received) : std::string();
    }

    UniqueHandle ready_;
    UniqueHandle cancelled_;
    typedef BOOL(WINAPI* CancelIoFn)(HANDLE);
    CancelIoFn cancel_io_ = nullptr;
    OVERLAPPED operation_{};
    char buffer_[16384];
    bool pending_ = false;
};

UniqueHandle duplicate_non_inheritable_handle(HANDLE handle, const char* label) {
    HANDLE duplicate = nullptr;
    if (DuplicateHandle(
            GetCurrentProcess(),
            handle,
            GetCurrentProcess(),
            &duplicate,
            0,
            FALSE,
            DUPLICATE_SAME_ACCESS
        )
        == 0) {
        throw std::runtime_error(last_error_message(label));
    }
    return UniqueHandle(duplicate);
}

void stop_uninstalled_process(HANDLE process, DWORD pid) {
    try {
        if (pid && win32_process_tree::process_tree_snapshot_supported())
            (void)win32_process_tree::terminate_process_descendants(pid);
    } catch (const std::exception& error) {
        log_message(LOG_WARN, "exec_launch_cleanup", error.what());
    }
    try {
        (void)win32_process_tree::terminate_and_wait(process);
    } catch (const std::exception& error) {
        log_message(LOG_WARN, "exec_launch_cleanup", error.what());
    }
}

void make_handle_non_inheritable(UniqueHandle* handle, const char* label) {
    UniqueHandle duplicate = duplicate_non_inheritable_handle(handle->get(), label);
    handle->reset(duplicate.release());
}

BasicMutex& inherited_handle_launch_mutex() {
    static BasicMutex mutex;
    return mutex;
}

DWORD windows_pipe_creation_flags(DWORD environment_flags) {
    // A detached cmd.exe can give external children a new console instead of
    // retaining redirected stdio. Hide the NT console without detaching it.
    // Win9x does not support CREATE_NO_WINDOW.
    const bool legacy_windows = (GetVersion() & 0x80000000UL) != 0U;
    return environment_flags | (legacy_windows ? DETACHED_PROCESS : CREATE_NO_WINDOW);
}

void write_stdin_to_pipe(const UniqueHandle& stdin_write, const std::string& chars) {
    const char* data = chars.data();
    std::size_t remaining = chars.size();
    while (remaining > 0U) {
        DWORD written = 0;
        if (WriteFile(stdin_write.get(), data, static_cast<DWORD>(remaining), &written, nullptr)
            == 0) {
            const DWORD error = GetLastError();
            if (is_win32_pipe_closed_error(error)) {
                throw ProcessStdinClosedError(
                    "stdin is closed for this session; rerun "
                    "exec_command with tty=true to keep stdin open"
                );
            }
            throw std::runtime_error(last_error_message("WriteFile"));
        }
        if (written == 0U) {
            throw std::runtime_error("WriteFile wrote zero bytes");
        }
        data += written;
        remaining -= static_cast<std::size_t>(written);
    }
}

struct PipeWriteState {
    PipeWriteState(UniqueHandle write_handle_value, const std::string& chars_value)
        : write_handle(std::move(write_handle_value)), chars(chars_value), completed(false) {}

    UniqueHandle write_handle;
    std::string chars;
    BasicMutex mutex;
    BasicCondVar cond;
    std::exception_ptr error;
    bool completed;
};

void run_pipe_write(const std::shared_ptr<PipeWriteState>& state) {
    std::exception_ptr error;
    try {
        write_stdin_to_pipe(state->write_handle, state->chars);
    } catch (...) {
        error = std::current_exception();
    }

    BasicLockGuard lock(state->mutex);
    state->error = error;
    state->completed = true;
    state->cond.broadcast();
}

void write_stdin_to_pipe_with_timeout(
    const UniqueHandle& stdin_write,
    const std::string& chars,
    unsigned long timeout_ms,
    const std::function<void()>& terminate
) {
    if (!stdin_write.valid()) {
        throw ProcessStdinClosedError(
            "stdin is closed for this session; rerun exec_command with "
            "tty=true to keep stdin open"
        );
    }

    UniqueHandle duplicate =
        duplicate_non_inheritable_handle(stdin_write.get(), "DuplicateHandle(stdin write)");
    const std::shared_ptr<PipeWriteState> state(new PipeWriteState(std::move(duplicate), chars));
    std::thread writer(run_pipe_write, state);

    bool completed = false;
    {
        platform::MonotonicDeadline deadline(timeout_ms);
        BasicLockGuard lock(state->mutex);
        while (!state->completed && !deadline.expired()) {
            state->cond.timed_wait_ms(state->mutex, deadline.remaining_ms());
        }
        completed = state->completed;
    }

    if (!completed) {
        terminate();
        writer.join();
        std::ostringstream message;
        message << "stdin write exceeded configured timeout of " << timeout_ms << " ms";
        throw ProcessStdinWriteTimeoutError(message.str());
    }

    writer.join();
    if (state->error) {
        std::rethrow_exception(state->error);
    }
}

bool process_has_exited(const UniqueHandle& process_handle, int* exit_code) {
    if (!process_handle.valid()) {
        *exit_code = 1;
        return true;
    }
    const DWORD waited = WaitForSingleObject(process_handle.get(), 0);
    if (waited == WAIT_FAILED)
        throw std::runtime_error(last_error_message("WaitForSingleObject(exec status)"));
    if (waited != WAIT_OBJECT_0) {
        return false;
    }
    DWORD raw_exit_code = 0;
    if (!GetExitCodeProcess(process_handle.get(), &raw_exit_code))
        throw std::runtime_error(last_error_message("GetExitCodeProcess(exec status)"));
    *exit_code = static_cast<int>(raw_exit_code);
    return true;
}

#ifdef REMOTE_EXEC_CPP_TESTING
bool simulate_missing_pipe_eof = false;
#endif

bool needs_pipe_eof_fallback() {
#ifdef REMOTE_EXEC_CPP_TESTING
    if (simulate_missing_pipe_eof) {
        return true;
    }
#endif
    return (GetVersion() & 0x80000000UL) != 0U;
}

class Win32ProcessSession : public ProcessSession {
public:
    Win32ProcessSession(
        UniqueHandle process_handle,
        DWORD process_id,
        UniqueHandle stdin_write,
        UniqueHandle stdout_read,
        unsigned long stdin_write_timeout_ms
    )
        : process_handle_(std::move(process_handle)), process_id_(process_id),
          stdin_write_(std::move(stdin_write)), stdout_read_(std::move(stdout_read)),
          stdin_write_timeout_ms_(stdin_write_timeout_ms),
          needs_pipe_eof_fallback_(needs_pipe_eof_fallback())
#ifdef REMOTE_EXEC_CPP_TESTING
          ,
          simulate_missing_pipe_eof_(simulate_missing_pipe_eof)
#endif
    {
    }

    ~Win32ProcessSession() override { close_io(); }
    void close_io() override {
        output_reader_.finish(stdout_read_.get());
        stdin_write_.reset();
        stdout_read_.reset();
        process_handle_.reset();
    }

    void write_stdin(const std::string& chars) override {
        UniqueHandle input;
        {
            BasicLockGuard lock(stop_mutex_);
            if (!stdin_write_.valid())
                throw ProcessStdinClosedError("stdin is closed");
            input = duplicate_non_inheritable_handle(
                stdin_write_.get(),
                "DuplicateHandle(stdin write)"
            );
        }
        write_stdin_to_pipe_with_timeout(input, chars, stdin_write_timeout_ms_, [this]() {
            terminate();
        });
    }

    void resize_pty(unsigned short rows, unsigned short cols) override {
        (void)rows;
        (void)cols;
        throw ProcessPtyResizeUnsupportedError("PTY resize requires a tty session");
    }

    std::string read_output(bool block, bool* eof, std::string* carry) override {
        *eof = false;
        if (output_reader_.cancelled())
            return "";
        if (!needs_pipe_eof_fallback_) {
            return canonical_filter_.push(decode_console_output_chunk(
                output_reader_.read(stdout_read_.get(), block ? INFINITE : 0U, eof),
                carry
            ));
        }
        // Win9x lacks a named-pipe server and can keep detached COMMAND.COM
        // writers open. Preserve that backend's existing 25ms fallback, with
        // cancellation as an event wake rather than a new polling mechanism.
        std::string output = read_console_output(stdout_read_.get(), false, eof, carry);
#ifdef REMOTE_EXEC_CPP_TESTING
        if (simulate_missing_pipe_eof_)
            *eof = false;
#endif
        if (block && output.empty() && !*eof)
            WaitForSingleObject(output_reader_.cancellation_event(), WINDOWS_PIPE_READ_POLL_MS);
        return canonical_filter_.push(output);
    }
    void cancel_output() override { output_reader_.cancel(); }

    unsigned long post_exit_drain_ms() const override {
        // A detached Win9x shell can leave an empty pipe open after root exit.
        return needs_pipe_eof_fallback_ ? 250UL : ProcessSession::post_exit_drain_ms();
    }

    std::string flush_carry(std::string* carry) override {
        std::string output = canonical_filter_.push(flush_console_output_carry(carry));
        output += canonical_filter_.finish();
        return output;
    }

    bool has_exited(int* exit_code, int* signal) override {
        *signal = 0;
        return process_has_exited(process_handle_, exit_code);
    }

    void wait_for_exit(int* exit_code, int* signal) override {
        *signal = 0;
        if (!process_handle_.valid()
            || WaitForSingleObject(process_handle_.get(), INFINITE) != WAIT_OBJECT_0) {
            throw std::runtime_error(last_error_message("WaitForSingleObject(exec exit)"));
        }
        DWORD raw_exit_code = 0;
        if (GetExitCodeProcess(process_handle_.get(), &raw_exit_code) == 0) {
            throw std::runtime_error(last_error_message("GetExitCodeProcess(exec exit)"));
        }
        *exit_code = static_cast<int>(raw_exit_code);
    }

    void terminate() override {
        BasicLockGuard lock(stop_mutex_);
        stdin_write_.reset();
        if (!process_handle_.valid()
            || WaitForSingleObject(process_handle_.get(), 0U) == WAIT_OBJECT_0)
            return;
        // The live root HANDLE pins its identity throughout discovery. Once it
        // exits, normal release/destruction never starts another tree walk.
        std::exception_ptr failure;
        try {
            if (process_id_ && win32_process_tree::process_tree_snapshot_supported())
                (void)win32_process_tree::terminate_process_descendants(process_id_);
        } catch (...) {
            failure = std::current_exception();
        }
        try {
            (void)win32_process_tree::terminate_and_wait(process_handle_.get());
        } catch (...) {
            if (!failure)
                failure = std::current_exception();
        }
        if (failure)
            std::rethrow_exception(failure);
    }

private:
    CancellablePipeReader output_reader_;
    CanonicalTextFilter canonical_filter_;
    BasicMutex stop_mutex_;
    UniqueHandle process_handle_;
    DWORD process_id_;
    UniqueHandle stdin_write_;
    UniqueHandle stdout_read_;
    unsigned long stdin_write_timeout_ms_;
    bool needs_pipe_eof_fallback_;
#ifdef REMOTE_EXEC_CPP_TESTING
    bool simulate_missing_pipe_eof_;
#endif
};

#ifdef REMOTE_EXEC_CPP_HAS_WINPTY
const unsigned short DEFAULT_PTY_ROWS = 24U;
const unsigned short DEFAULT_PTY_COLS = 120U;
const DWORD WINPTY_OPEN_TIMEOUT_MS = 10UL * 1000UL;
const unsigned long WINPTY_OUTPUT_DEBOUNCE_MS = 150UL;
const unsigned long WINPTY_OUTPUT_MAX_HOLD_MS = 500UL;

bool is_wine_runtime() {
    const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    return ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

DWORD process_id_from_process_handle(HANDLE process) {
    typedef LONG NTSTATUS;
    typedef NTSTATUS(WINAPI * NtQueryInformationProcessFn)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    struct ProcessBasicInformation {
        PVOID reserved1;
        PVOID peb_base_address;
        PVOID reserved2[2];
        ULONG_PTR unique_process_id;
        PVOID reserved3;
    };

    if (process == nullptr || process == INVALID_HANDLE_VALUE) {
        return 0U;
    }

    const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    if (ntdll == nullptr) {
        return 0U;
    }
    const NtQueryInformationProcessFn query =
        remote_exec_win32::proc_address_as<NtQueryInformationProcessFn>(
            GetProcAddress(ntdll, "NtQueryInformationProcess")
        );
    if (query == nullptr) {
        return 0U;
    }

    ProcessBasicInformation info;
    ZeroMemory(&info, sizeof(info));
    const NTSTATUS status = query(process, 0, &info, sizeof(info), nullptr);
    if (status < 0 || info.unique_process_id == 0U) {
        return 0U;
    }
    return static_cast<DWORD>(info.unique_process_id);
}

std::string utf8_from_wide(const std::wstring& wide) {
    try {
        return win32_utf8::utf8_from_wide(wide);
    } catch (const std::exception& ex) {
        throw std::runtime_error(
            std::string("unable to encode UTF-8 from Win32 wide string: ") + ex.what()
        );
    }
}

class WinptyErrorHandle {
public:
    WinptyErrorHandle() : error_(nullptr) {}
    ~WinptyErrorHandle() { reset(); }

    winpty_error_ptr_t* out_ptr() {
        reset();
        return &error_;
    }

    winpty_error_ptr_t get() const { return error_; }

    void reset() {
        if (error_ != nullptr) {
            winpty_error_free(error_);
            error_ = nullptr;
        }
    }

private:
    winpty_error_ptr_t error_;
};

std::string winpty_error_message(const char* prefix, WinptyErrorHandle* error) {
    std::ostringstream out;
    out << prefix << " failed";
    if (error->get() != nullptr) {
        out << ": " << utf8_from_wide(winpty_error_msg(error->get()));
        const DWORD code = winpty_error_code(error->get());
        if (code != WINPTY_ERROR_SUCCESS) {
            out << " (error " << code << ")";
        }
    }
    return out.str();
}

template <typename T, void (*FreeFn)(T*)> class UniqueWinptyPtr {
public:
    UniqueWinptyPtr() : ptr_(nullptr) {}
    explicit UniqueWinptyPtr(T* ptr) : ptr_(ptr) {}
    ~UniqueWinptyPtr() { reset(); }

    UniqueWinptyPtr(UniqueWinptyPtr&& other) : ptr_(other.release()) {}

    UniqueWinptyPtr& operator=(UniqueWinptyPtr&& other) {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    UniqueWinptyPtr(const UniqueWinptyPtr&) = delete;
    UniqueWinptyPtr& operator=(const UniqueWinptyPtr&) = delete;

    T* get() const { return ptr_; }

    bool valid() const { return ptr_ != nullptr; }

    T* release() {
        T* released = ptr_;
        ptr_ = nullptr;
        return released;
    }

    void reset(T* ptr = nullptr) {
        if (ptr_ != nullptr) {
            FreeFn(ptr_);
        }
        ptr_ = ptr;
    }

private:
    T* ptr_;
};

typedef UniqueWinptyPtr<winpty_config_t, winpty_config_free> UniqueWinptyConfig;
typedef UniqueWinptyPtr<winpty_spawn_config_t, winpty_spawn_config_free> UniqueWinptySpawnConfig;
typedef UniqueWinptyPtr<winpty_t, winpty_free> UniqueWinpty;

UniqueWinptyConfig create_winpty_config() {
    WinptyErrorHandle error;
    UniqueWinptyConfig config(winpty_config_new(WINPTY_FLAG_COLOR_ESCAPES, error.out_ptr()));
    if (!config.valid()) {
        throw std::runtime_error(winpty_error_message("winpty_config_new", &error));
    }
    winpty_config_set_initial_size(config.get(), DEFAULT_PTY_COLS, DEFAULT_PTY_ROWS);
    winpty_config_set_mouse_mode(config.get(), WINPTY_MOUSE_MODE_NONE);
    winpty_config_set_agent_timeout(config.get(), WINPTY_OPEN_TIMEOUT_MS);
    return config;
}

UniqueWinpty open_winpty_session() {
    UniqueWinptyConfig config = create_winpty_config();
    WinptyErrorHandle error;
    UniqueWinpty winpty(winpty_open(config.get(), error.out_ptr()));
    if (!winpty.valid()) {
        throw std::runtime_error(winpty_error_message("winpty_open", &error));
    }
    return winpty;
}

UniqueHandle open_winpty_pipe(LPCWSTR name, DWORD desired_access) {
    HANDLE handle = CreateFileW(
        name,
        desired_access,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | (desired_access == GENERIC_READ ? FILE_FLAG_OVERLAPPED : 0U),
        nullptr
    );
    if (handle == INVALID_HANDLE_VALUE) {
        throw std::runtime_error(last_error_message("CreateFileW"));
    }
    return UniqueHandle(handle);
}

struct SpawnedWinptyProcess {
    UniqueHandle process_handle;
    DWORD process_id;
};

SpawnedWinptyProcess spawn_winpty_process(
    winpty_t* winpty,
    const std::string& command,
    const std::string& workdir,
    const std::string& shell,
    const std::string& windows_posix_root,
    bool login
) {
    const std::string command_line = windows_process_command_line(command, shell, login);
    std::wstring wide_command_line = win32_utf8::wide_from_utf8(command_line);
    std::wstring wide_workdir =
        workdir.empty() ? std::wstring() : win32_utf8::wide_from_utf8(workdir);
    std::vector<wchar_t> environment =
        wide_environment_block(platform::should_set_chere_invoking(shell, windows_posix_root));

    WinptyErrorHandle error;
    UniqueWinptySpawnConfig spawn_config(winpty_spawn_config_new(
        WINPTY_SPAWN_FLAG_EXIT_AFTER_SHUTDOWN,
        nullptr,
        wide_command_line.c_str(),
        workdir.empty() ? nullptr : wide_workdir.c_str(),
        &environment[0],
        error.out_ptr()
    ));
    if (!spawn_config.valid()) {
        throw std::runtime_error(winpty_error_message("winpty_spawn_config_new", &error));
    }

    HANDLE process_handle = nullptr;
    HANDLE thread_handle = nullptr;
    DWORD create_process_error = 0;
    if (winpty_spawn(
            winpty,
            spawn_config.get(),
            &process_handle,
            &thread_handle,
            &create_process_error,
            error.out_ptr()
        )
        == FALSE) {
        if (error.get() != nullptr) {
            throw std::runtime_error(winpty_error_message("winpty_spawn", &error));
        }
        throw std::runtime_error(error_message_from_code("CreateProcessW", create_process_error));
    }

    UniqueHandle process(process_handle);
    UniqueHandle thread(thread_handle);
    thread.reset();

    SpawnedWinptyProcess spawned;
    spawned.process_handle = std::move(process);
    spawned.process_id = process_id_from_process_handle(spawned.process_handle.get());
    return spawned;
}

std::string read_winpty_available_raw(HANDLE pipe, bool* eof) {
    return read_pipe_available_raw(pipe, eof, true);
}

class WinptyProcessSession : public ProcessSession {
public:
    WinptyProcessSession(
        UniqueWinpty winpty,
        UniqueHandle agent_handle,
        UniqueHandle process_handle,
        DWORD process_id,
        UniqueHandle stdin_write,
        UniqueHandle stdout_read,
        unsigned long stdin_write_timeout_ms
    )
        : winpty_(std::move(winpty)), agent_handle_(std::move(agent_handle)),
          process_handle_(std::move(process_handle)), process_id_(process_id),
          stdin_write_(std::move(stdin_write)), stdout_read_(std::move(stdout_read)),
          stdin_write_timeout_ms_(stdin_write_timeout_ms),
          output_filter_(WINPTY_OUTPUT_DEBOUNCE_MS, WINPTY_OUTPUT_MAX_HOLD_MS) {}

    ~WinptyProcessSession() override { close_io(); }
    void finish_output() override {
        {
            BasicLockGuard lock(stop_mutex_);
            if (!winpty_.valid())
                return;
            WinptyErrorHandle error;
            if (!winpty_finish_output(winpty_.get(), error.out_ptr()))
                throw std::runtime_error(winpty_error_message("winpty_finish_output", &error));
        }
        // Its final scrape drains through the concurrent reader before EOF.
        // Never hold the control lock while waiting: abandonment can interrupt
        // a backpressured agent by closing its control connection.
        if (WaitForSingleObject(agent_handle_.get(), INFINITE) != WAIT_OBJECT_0)
            throw std::runtime_error(last_error_message("WaitForSingleObject(winpty agent)"));
    }
    void close_io() override {
        output_reader_.finish(stdout_read_.get());
        stdin_write_.reset();
        stdout_read_.reset();
        winpty_.reset();
        agent_handle_.reset();
        process_handle_.reset();
    }

    void write_stdin(const std::string& chars) override {
        UniqueHandle input;
        {
            BasicLockGuard lock(stop_mutex_);
            if (!stdin_write_.valid())
                throw ProcessStdinClosedError("stdin is closed");
            input = duplicate_non_inheritable_handle(
                stdin_write_.get(),
                "DuplicateHandle(stdin write)"
            );
        }
        write_stdin_to_pipe_with_timeout(input, chars, stdin_write_timeout_ms_, [this]() {
            terminate();
        });
    }

    void resize_pty(unsigned short rows, unsigned short cols) override {
        BasicLockGuard lock(stop_mutex_);
        if (rows == 0U || cols == 0U) {
            throw ProcessPtyResizeUnsupportedError("PTY rows and cols must be greater than zero");
        }
        WinptyErrorHandle error;
        if (winpty_set_size(
                winpty_.get(),
                static_cast<int>(cols),
                static_cast<int>(rows),
                error.out_ptr()
            )
            == FALSE) {
            throw std::runtime_error(winpty_error_message("winpty_set_size", &error));
        }
    }

    std::string read_output(bool block, bool* eof, std::string* carry) override {
        *eof = false;
        for (;;) {
            std::string output = flush_due_output();
            if (!output.empty())
                return output;
            DWORD wait = block ? INFINITE : 0U;
            const auto deadline = output_filter_.next_deadline_ms();
            if (block && deadline) {
                const auto now = platform::monotonic_ms();
                wait = static_cast<DWORD>(
                    deadline <= now ? 0U : std::min<std::uint64_t>(deadline - now, 0xfffffffeU)
                );
            }
            output = filter_raw(output_reader_.read(stdout_read_.get(), wait, eof), carry);
            if (output_reader_.cancelled())
                return output;
            if (*eof)
                return output + flush_carry(carry);
            if (!output.empty() || !block)
                return output;
        }
    }
    void cancel_output() override { output_reader_.cancel(); }

    std::string flush_carry(std::string* carry) override {
        const std::string decoded = utf8_stream_decode::decode_utf8_stream_chunk(carry, "", true);
        return output_filter_.filter_chunk(decoded) + output_filter_.drain_pending();
    }

    bool has_exited(int* exit_code, int* signal) override {
        *signal = 0;
        return process_has_exited(process_handle_, exit_code);
    }

    void wait_for_exit(int* exit_code, int* signal) override {
        *signal = 0;
        if (!process_handle_.valid()
            || WaitForSingleObject(process_handle_.get(), INFINITE) != WAIT_OBJECT_0) {
            throw std::runtime_error(last_error_message("WaitForSingleObject(exec exit)"));
        }
        DWORD raw_exit_code = 0;
        if (GetExitCodeProcess(process_handle_.get(), &raw_exit_code) == 0) {
            throw std::runtime_error(last_error_message("GetExitCodeProcess(exec exit)"));
        }
        *exit_code = static_cast<int>(raw_exit_code);
    }

    void terminate() override {
        BasicLockGuard lock(stop_mutex_);
        std::exception_ptr failure;
        if (process_handle_.valid()
            && WaitForSingleObject(process_handle_.get(), 0U) != WAIT_OBJECT_0) {
            try {
                if (process_id_ && win32_process_tree::process_tree_snapshot_supported())
                    (void)win32_process_tree::terminate_process_descendants(process_id_);
            } catch (...) {
                failure = std::current_exception();
            }
            try {
                (void)win32_process_tree::terminate_and_wait(process_handle_.get());
            } catch (...) {
                if (!failure)
                    failure = std::current_exception();
            }
        }
        // Agent exit is a separate owned resource. A descendant failure must
        // not skip terminating our root or releasing and joining our agent.
        stdin_write_.reset();
        winpty_.reset();
        if (agent_handle_.valid()
            && WaitForSingleObject(agent_handle_.get(), INFINITE) != WAIT_OBJECT_0 && !failure)
            failure = std::make_exception_ptr(
                std::runtime_error(last_error_message("WaitForSingleObject(winpty agent)"))
            );
        if (failure)
            std::rethrow_exception(failure);
    }

private:
    std::string filter_raw(const std::string& raw, std::string* carry) {
        const std::string decoded = utf8_stream_decode::decode_utf8_stream_chunk(carry, raw, false);
        return output_filter_.filter_chunk(decoded);
    }

    std::string read_and_filter_available(bool* eof, std::string* carry) {
        return filter_raw(read_winpty_available_raw(stdout_read_.get(), eof), carry)
               + flush_due_output();
    }

    std::string flush_due_output() { return output_filter_.flush_due(); }

    CancellablePipeReader output_reader_;
    BasicMutex stop_mutex_;
    UniqueWinpty winpty_;
    UniqueHandle agent_handle_;
    UniqueHandle process_handle_;
    DWORD process_id_;
    UniqueHandle stdin_write_;
    UniqueHandle stdout_read_;
    unsigned long stdin_write_timeout_ms_;
    WinptyOutputFilter output_filter_;
};

std::unique_ptr<ProcessSession> launch_winpty_process_session(
    const std::string& command,
    const std::string& workdir,
    const std::string& shell,
    const std::string& windows_posix_root,
    bool login,
    unsigned long stdin_write_timeout_ms
) {
    UniqueWinpty winpty = open_winpty_session();
    UniqueHandle stdin_write(open_winpty_pipe(winpty_conin_name(winpty.get()), GENERIC_WRITE));
    UniqueHandle stdout_read(open_winpty_pipe(winpty_conout_name(winpty.get()), GENERIC_READ));
    UniqueHandle agent = duplicate_non_inheritable_handle(
        winpty_agent_process(winpty.get()),
        "DuplicateHandle(winpty agent)"
    );
    SpawnedWinptyProcess process =
        spawn_winpty_process(winpty.get(), command, workdir, shell, windows_posix_root, login);
    try {
        return std::unique_ptr<ProcessSession>(new WinptyProcessSession(
            std::move(winpty),
            duplicate_non_inheritable_handle(agent.get(), "DuplicateHandle(agent owner)"),
            duplicate_non_inheritable_handle(
                process.process_handle.get(),
                "DuplicateHandle(exec owner)"
            ),
            process.process_id,
            std::move(stdin_write),
            std::move(stdout_read),
            stdin_write_timeout_ms
        ));
    } catch (...) {
        stop_uninstalled_process(process.process_handle.get(), process.process_id);
        winpty.reset();
        (void)WaitForSingleObject(agent.get(), INFINITE);
        throw;
    }
}
#endif

} // namespace

std::unique_ptr<ProcessSession> ProcessSession::launch(
    const std::string& command,
    const std::string& workdir,
    const std::string& shell,
    const std::string& windows_posix_root,
    bool login,
    bool tty,
    unsigned long stdin_write_timeout_ms
) {
    if (tty) {
#ifdef REMOTE_EXEC_CPP_HAS_WINPTY
        if (!process_session_supports_pty()) {
            throw std::runtime_error("tty is not supported on this host");
        }
        return launch_winpty_process_session(
            command,
            workdir,
            shell,
            windows_posix_root,
            login,
            stdin_write_timeout_ms
        );
#else
        throw std::runtime_error("tty is not supported on this host");
#endif
    }

    BasicLockGuard launch_lock(inherited_handle_launch_mutex());
    PipePair stdout_pipe = create_output_pipe_pair();
    PipePair stdin_pipe = create_pipe_pair("CreatePipe(stdin)");
    make_handle_non_inheritable(&stdout_pipe.read_end, "DuplicateHandle(stdout)");
    make_handle_non_inheritable(&stdin_pipe.write_end, "DuplicateHandle(stdin)");

    remote_exec_win32::NativeStartupInfo startup_info;
    ZeroMemory(&startup_info, sizeof(startup_info));
    startup_info.cb = sizeof(startup_info);
    startup_info.dwFlags = STARTF_USESTDHANDLES;
    startup_info.hStdInput = stdin_pipe.read_end.get();
    startup_info.hStdOutput = stdout_pipe.write_end.get();
    startup_info.hStdError = stdout_pipe.write_end.get();

    PROCESS_INFORMATION process_info;
    ZeroMemory(&process_info, sizeof(process_info));

    const std::string command_line = windows_process_command_line(command, shell, login);
    remote_exec_win32::NativeString native_command_line =
        remote_exec_win32::native_from_utf8(command_line, "CreateProcess");
    std::vector<remote_exec_win32::NativeChar> mutable_command_line(
        native_command_line.begin(),
        native_command_line.end()
    );
    mutable_command_line.push_back(remote_exec_win32::native_char('\0'));
    const remote_exec_win32::NativeString native_workdir =
        workdir.empty() ? remote_exec_win32::NativeString()
                        : remote_exec_win32::native_from_utf8(workdir, "CreateProcess");
    NativeEnvironmentBlock environment =
        native_environment_block(platform::should_set_chere_invoking(shell, windows_posix_root));

    const BOOL created = remote_exec_win32::create_process_native(
        nullptr,
        &mutable_command_line[0],
        nullptr,
        nullptr,
        TRUE,
        windows_pipe_creation_flags(environment.creation_flags),
        &environment.data[0],
        workdir.empty() ? nullptr : native_workdir.c_str(),
        &startup_info,
        &process_info
    );

    stdin_pipe.read_end.reset();
    stdout_pipe.write_end.reset();
    // Non-tty commands see EOF on stdin on every host.
    stdin_pipe.write_end.reset();

    if (created == 0) {
        throw std::runtime_error(
            last_error_message(remote_exec_win32::native_api_name("CreateProcess").c_str())
        );
    }

    UniqueHandle process_handle(process_info.hProcess);
    UniqueHandle thread_handle(process_info.hThread);
    thread_handle.reset();

    try {
        return std::unique_ptr<ProcessSession>(new Win32ProcessSession(
            duplicate_non_inheritable_handle(process_handle.get(), "DuplicateHandle(exec owner)"),
            process_info.dwProcessId,
            std::move(stdin_pipe.write_end),
            std::move(stdout_pipe.read_end),
            stdin_write_timeout_ms
        ));
    } catch (...) {
        stop_uninstalled_process(process_handle.get(), process_info.dwProcessId);
        throw;
    }
}

bool process_session_supports_pty() {
#ifdef REMOTE_EXEC_CPP_HAS_WINPTY
    static const bool supported = []() {
        if (is_wine_runtime()) {
            return false;
        }
        try {
            UniqueWinpty probe = open_winpty_session();
            return probe.valid();
        } catch (const std::exception& ex) {
            log_message(
                LOG_WARN,
                "process_session",
                std::string("WinPTY probe failed; tty support disabled: ") + ex.what()
            );
            return false;
        }
    }();
    return supported;
#else
    return false;
#endif
}

#ifdef REMOTE_EXEC_CPP_TESTING
void set_windows_missing_pipe_eof_for_test(bool enabled) {
    simulate_missing_pipe_eof = enabled;
}
#endif

#endif
