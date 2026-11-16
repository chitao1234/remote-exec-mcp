#ifndef _WIN32

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "core/logging.h"
#include "core/text_utils.h"
#include "exec/control_sequence_filter.h"
#include "exec/locale.h"
#include "exec/posix_child_reaper.h"
#include "exec/process_environment.h"
#include "exec/process_session.h"
#include "exec/utf8_stream_decode.h"
#include "platform/basic_mutex.h"
#include "platform/platform.h"
#include "platform/posix_fd.h"
#include "platform/posix_process.h"
#include "platform/posix_signal.h"

extern char** environ;

namespace {

const unsigned short DEFAULT_PTY_ROWS = 24;
const unsigned short DEFAULT_PTY_COLS = 120;

// Grace period for cooperative shutdown before escalating from SIGTERM to SIGKILL.
const int TERMINATE_GRACE_MS = 50;
const unsigned long PTY_READ_POLL_INTERVAL_MS = 25UL;
const std::size_t PROCESS_OUTPUT_READ_BUFFER_SIZE = 4U * 1024U;
using posix_fd::UniqueFd;

#ifdef REMOTE_EXEC_CPP_TESTING
std::atomic<unsigned long> g_test_exit_poll_delay_ms(0UL);

void maybe_apply_test_exit_poll_delay() {
    const unsigned long delay_ms = g_test_exit_poll_delay_ms.load();
    if (delay_ms > 0UL) {
        platform::sleep_ms(delay_ms);
    }
}
#else
void maybe_apply_test_exit_poll_delay() {
}
#endif

struct PosixPipePair {
    UniqueFd read_end;
    UniqueFd write_end;
};

struct PosixPtyPair {
    UniqueFd master;
    std::string slave_path;
};

void set_fd_cloexec_or_throw(int fd, const std::string& label) {
    if (!posix_fd::set_cloexec(fd)) {
        throw std::runtime_error(
            errno_error::operation_failed(label + " fcntl(FD_CLOEXEC)", errno)
        );
    }
}

PosixPipePair create_posix_pipe(const char* label) {
    int fds[2];
    if (posix_fd::create_cloexec_pipe(fds) != 0) {
        throw std::runtime_error(errno_error::operation_failed(label, errno));
    }
    PosixPipePair pair;
    pair.read_end.reset(fds[0]);
    pair.write_end.reset(fds[1]);
    return pair;
}

UniqueFd open_dev_null_read() {
    int raw_fd = posix_fd::open_cloexec_path("/dev/null", O_RDONLY);
    UniqueFd fd(raw_fd);
    if (!fd.valid()) {
        throw std::runtime_error(errno_error::operation_failed("open(/dev/null)", errno));
    }
    return fd;
}

void kill_process_group(pid_t pid) {
    (void)posix_process::signal_process_group(pid, SIGTERM);
    platform::sleep_ms(TERMINATE_GRACE_MS);
    (void)posix_process::signal_process_group(pid, SIGKILL);
}

PosixPtyPair create_posix_pty() {
    if (!posix_fd::pty_api_available()) {
        throw std::runtime_error("POSIX PTY APIs are unavailable");
    }

    UniqueFd master(posix_fd::open_pty_master(O_RDWR | O_NOCTTY));
    if (!master.valid()) {
        throw std::runtime_error(errno_error::operation_failed("posix_openpt", errno));
    }
    set_fd_cloexec_or_throw(master.get(), "pty master");
    if (!posix_fd::set_nonblocking(master.get())) {
        throw std::runtime_error(
            errno_error::operation_failed("fcntl(O_NONBLOCK on pty master)", errno)
        );
    }
    if (posix_fd::grant_pty(master.get()) != 0) {
        throw std::runtime_error(errno_error::operation_failed("grantpt", errno));
    }
    if (posix_fd::unlock_pty(master.get()) != 0) {
        throw std::runtime_error(errno_error::operation_failed("unlockpt", errno));
    }
    std::string slave_path;
    if (!posix_fd::pty_slave_path(master.get(), &slave_path)) {
        throw std::runtime_error(errno_error::operation_failed("ptsname", errno));
    }

    PosixPtyPair pair;
    pair.master = std::move(master);
    pair.slave_path = slave_path;
    return pair;
}

// illumos PTY slaves need these STREAMS modules before terminal ioctls work.
const char* configure_pty_slave_terminal_modules(int fd) {
#ifdef __sun
    if (posix_fd::push_stream_module(fd, "ptem") != 0) {
        return "ioctl(I_PUSH, ptem on pty slave)";
    }
    if (posix_fd::push_stream_module(fd, "ldterm") != 0) {
        return "ioctl(I_PUSH, ldterm on pty slave)";
    }
#else
    (void)fd;
#endif
    return nullptr;
}

void verify_posix_pty_launch_setup(const PosixPtyPair& pair) {
    UniqueFd slave(posix_fd::open_cloexec_path(pair.slave_path.c_str(), O_RDWR | O_NOCTTY));
    if (!slave.valid()) {
        throw std::runtime_error(errno_error::operation_failed("open(pty slave)", errno));
    }
    const char* terminal_setup_error = configure_pty_slave_terminal_modules(slave.get());
    if (terminal_setup_error != nullptr) {
        throw std::runtime_error(errno_error::operation_failed(terminal_setup_error, errno));
    }
    if (!posix_fd::set_pty_window_size(slave.get(), DEFAULT_PTY_ROWS, DEFAULT_PTY_COLS)) {
        throw std::runtime_error(
            errno_error::operation_failed("ioctl(TIOCSWINSZ on pty slave)", errno)
        );
    }
}

bool readable_now(int fd) {
    bool readable = false;
    if (posix_fd::poll_readable_or_hangup(fd, 0UL, &readable) != 0) {
        throw std::runtime_error(errno_error::operation_failed("poll", errno));
    }
    return readable;
}

void wait_until_readable(int fd) {
    if (posix_fd::wait_until_readable_or_hangup(fd) != 0) {
        throw std::runtime_error(errno_error::operation_failed("poll", errno));
    }
}

struct ExecEnvironment {
    std::vector<std::string> values;
    std::vector<char*> pointers;

    void refresh_pointers() {
        pointers.clear();
        pointers.reserve(values.size() + 1U);
        for (std::size_t i = 0; i < values.size(); ++i) {
            pointers.push_back(const_cast<char*>(values[i].c_str()));
        }
        pointers.push_back(nullptr);
    }
};

bool env_key_matches(const std::string& entry, const char* key) {
    const std::size_t key_len = std::strlen(key);
    return entry.size() > key_len && entry.compare(0, key_len, key) == 0 && entry[key_len] == '=';
}

void upsert_env_value(std::vector<std::string>* values, const std::string& assignment) {
    const std::size_t equals = assignment.find('=');
    const std::string key = equals == std::string::npos ? assignment : assignment.substr(0, equals);
    for (std::size_t i = 0; i < values->size(); ++i) {
        if (env_key_matches((*values)[i], key.c_str())) {
            (*values)[i] = assignment;
            return;
        }
    }
    values->push_back(assignment);
}

void remove_env_key(std::vector<std::string>* values, const char* key) {
    std::vector<std::string> filtered;
    filtered.reserve(values->size());
    for (std::size_t i = 0; i < values->size(); ++i) {
        if (!env_key_matches((*values)[i], key)) {
            filtered.push_back((*values)[i]);
        }
    }
    values->swap(filtered);
}

ExecEnvironment build_exec_environment_values(
    const std::string& shell,
    const std::string& windows_posix_root
) {
    ExecEnvironment env;
    for (char** current = environ; current != nullptr && *current != nullptr; ++current) {
        // LC_ALL and the LC_* category variables outrank LANG and LC_CTYPE, so
        // an inherited override would defeat the locale plan applied below.
        if (std::strncmp(*current, "LC_", 3U) == 0) {
            continue;
        }
        env.values.push_back(*current);
    }
    remove_env_key(&env.values, "LANG");
    const std::vector<ProcessEnvironmentPair> normalized_pairs =
        normalized_process_environment_pairs(resolved_locale_env_plan().as_pairs());
    for (std::size_t i = 0; i < normalized_pairs.size(); ++i) {
        upsert_env_value(&env.values, normalized_pairs[i].first + "=" + normalized_pairs[i].second);
    }
    if (platform::should_set_chere_invoking(shell, windows_posix_root)) {
        upsert_env_value(&env.values, "CHERE_INVOKING=1");
    }
    return env;
}

bool is_path_like_command(const std::string& command) {
    return command.find('/') != std::string::npos;
}

std::string path_env_from(const ExecEnvironment& env) {
    for (std::size_t i = 0; i < env.values.size(); ++i) {
        if (env_key_matches(env.values[i], "PATH")) {
            return env.values[i].substr(5);
        }
    }
    return "/bin:/usr/bin";
}

std::string resolve_exec_path(const std::string& program, const ExecEnvironment& env) {
    if (program.empty() || is_path_like_command(program)) {
        return program;
    }

    const std::string path = path_env_from(env);
    std::string current;
    for (std::size_t i = 0; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != ':') {
            current.push_back(path[i]);
            continue;
        }
        const std::string dir = current.empty() ? "." : current;
        const std::string candidate = dir + "/" + program;
        if (posix_fd::access_path(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }
        current.clear();
    }
    return program;
}

std::vector<char*> build_exec_argv(const std::vector<std::string>& argv) {
    std::vector<char*> exec_argv;
    exec_argv.reserve(argv.size() + 1U);
    for (std::size_t i = 0; i < argv.size(); ++i) {
        exec_argv.push_back(const_cast<char*>(argv[i].c_str()));
    }
    exec_argv.push_back(nullptr);
    return exec_argv;
}

void exec_shell_child(
    const std::vector<char*>& exec_argv,
    const std::string& executable_path,
    const ExecEnvironment& environment,
    const std::string& workdir
) {
    if (posix_signal::restore_default(SIGPIPE) != 0) {
        _exit(126);
    }
    if (!workdir.empty() && posix_fd::change_directory(workdir.c_str()) != 0) {
        _exit(126);
    }

    posix_process::execve_process(
        executable_path.c_str(),
        const_cast<char* const*>(&exec_argv[0]),
        const_cast<char* const*>(&environment.pointers[0])
    );
    _exit(127);
}

void record_exit_status(int status, int* exit_code, int* signal) {
    *signal = 0;
    if (WIFEXITED(status)) {
        *exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        *signal = WTERMSIG(status);
        *exit_code = 128 + *signal;
    } else {
        *exit_code = 1;
    }
}

class PosixProcessSession : public ProcessSession {
public:
    PosixProcessSession(
        pid_t pid,
        bool tty,
        UniqueFd input_write,
        UniqueFd output_read,
        unsigned long timeout_ms
    )
        : pid_(pid), tty_(tty), input_write_(std::move(input_write)),
          output_read_(std::move(output_read)), stdin_timeout_ms_(timeout_ms), reaped_(false),
          exit_code_(0), signal_(0) {
        register_posix_child(pid_);
    }

    ~PosixProcessSession() override { terminate(); }

    int input_fd() const override { return input_write_.get(); }
    std::size_t write_stdin_some(const char* data, std::size_t size) override {
        if (!input_write_.valid())
            throw ProcessStdinClosedError("stdin is closed");
        struct pollfd fd = {input_write_.get(), POLLOUT, 0};
        if (::poll(&fd, 1U, 0) > 0 && (fd.revents & (POLLHUP | POLLERR | POLLNVAL)))
            throw ProcessStdinClosedError("stdin is closed");
        const auto written = posix_fd::write_retry(input_write_.get(), data, size);
        if (written > 0)
            return static_cast<std::size_t>(written);
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0U;
        throw ProcessStdinClosedError("stdin is closed");
    }
    void write_stdin(const std::string& chars) override {
        platform::MonotonicDeadline deadline(stdin_timeout_ms_);
        std::size_t offset = 0U;
        while (offset < chars.size()) {
            offset += write_stdin_some(chars.data() + offset, chars.size() - offset);
            if (offset == chars.size())
                return;
            if (deadline.expired()) {
                terminate();
                throw ProcessStdinWriteTimeoutError("stdin write timed out");
            }
            struct pollfd fd = {input_write_.get(), POLLOUT, 0};
            if (posix_eintr::poll_for_ms(&fd, 1U, deadline.remaining_ms()) < 0)
                throw ProcessStdinClosedError("stdin poll failed");
            if (fd.revents & (POLLHUP | POLLERR | POLLNVAL))
                throw ProcessStdinClosedError("stdin is closed");
        }
    }

    void resize_pty(unsigned short rows, unsigned short cols) override {
        if (!tty_ || !input_write_.valid()) {
            throw ProcessPtyResizeUnsupportedError("PTY resize requires a tty session");
        }
        if (rows == 0U || cols == 0U) {
            throw ProcessPtyResizeUnsupportedError("PTY rows and cols must be greater than zero");
        }
        if (!posix_fd::set_pty_window_size(input_write_.get(), rows, cols)) {
            throw std::runtime_error(errno_error::operation_failed("ioctl(TIOCSWINSZ)", errno));
        }
    }

    void queue_terminal_response(const std::string& response) {
        if (response.empty()) {
            return;
        }
        pending_terminal_response_.append(response);
        flush_terminal_response();
    }

    void flush_terminal_response() {
        while (!pending_terminal_response_.empty() && input_write_.valid()) {
            const ssize_t written = posix_fd::write_retry(
                input_write_.get(),
                pending_terminal_response_.data(),
                pending_terminal_response_.size()
            );
            if (written < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return;
                }
                pending_terminal_response_.clear();
                return;
            }
            if (written == 0) {
                return;
            }
            pending_terminal_response_.erase(0U, static_cast<std::size_t>(written));
        }
    }

    std::string read_output(bool block, bool* eof, std::string* carry) override {
        if (tty_) {
            flush_terminal_response();
        }
        *eof = false;
        std::string raw;
        char buffer[PROCESS_OUTPUT_READ_BUFFER_SIZE];
        const int read_fd = output_read_.valid() ? output_read_.get() : input_write_.get();
        bool drain_pty_after_exit = false;
        if (block) {
            drain_pty_after_exit = wait_for_output_readable(read_fd);
        }
        // When a tty session's output may resume after a stall, either poll
        // and retry (blocking mode) or stop without EOF (non-blocking mode).
        // Returns true when the caller should continue reading; otherwise
        // sets *eof as appropriate and returns false.
        const auto continue_after_pty_output_stall = [this, &block, eof]() -> bool {
            if (!tty_ || !output_may_resume()) {
                *eof = true;
                return false;
            }
            if (block) {
                platform::sleep_ms(1UL);
                return true;
            }
            return false;
        };
        while (raw.size() < 256U * 1024U
               && (block || drain_pty_after_exit || readable_now(read_fd))) {
            const ssize_t read_count = posix_fd::read_retry(read_fd, buffer, sizeof(buffer));
            if (read_count > 0) {
                raw.append(buffer, static_cast<std::size_t>(read_count));
                block = false;
                continue;
            }
            if (read_count == 0) {
                if (continue_after_pty_output_stall()) {
                    continue;
                }
                break;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (tty_ && (drain_pty_after_exit || !output_may_resume())) {
                    *eof = true;
                }
                break;
            }
            if (errno == EIO) {
                if (continue_after_pty_output_stall()) {
                    continue;
                }
                break;
            }
            throw std::runtime_error(errno_error::operation_failed("read(stdout)", errno));
        }
        const std::string decoded = utf8_stream_decode::decode_utf8_stream_chunk(carry, raw, false);
        if (!tty_) {
            return canonical_filter_.push(decoded);
        }
        const ControlSequenceResult filtered = terminal_filter_.filter_chunk(decoded);
        queue_terminal_response(filtered.response);
        return filtered.output;
    }

    std::string flush_carry(std::string* carry) override {
        const std::string decoded = utf8_stream_decode::decode_utf8_stream_chunk(carry, "", true);
        if (tty_) {
            const ControlSequenceResult filtered = terminal_filter_.filter_chunk(decoded);
            queue_terminal_response(filtered.response);
            return filtered.output + terminal_filter_.drain_pending();
        }
        std::string output = canonical_filter_.push(decoded);
        output += canonical_filter_.finish();
        return output;
    }

    bool has_exited(int* exit_code, int* signal) override {
        maybe_apply_test_exit_poll_delay();
        BasicLockGuard lock(exit_status_mutex_);
        return poll_exit_locked(exit_code, signal);
    }

    void wait_for_exit(int* exit_code, int* signal) override {
        int status = 0;
        (void)wait_posix_child_exit_event(pid_, &status);
        BasicLockGuard lock(exit_status_mutex_);
        // Consume the reaper's status while holding the same lock used by PTY
        // readers to publish their cached status. Until then it must remain
        // available to a reader racing this waiter.
        (void)wait_posix_child_exit(pid_, &status);
        if (!reaped_) {
            record_exit_status(status, &exit_code_, &signal_);
            reaped_ = true;
        }
        *exit_code = exit_code_;
        *signal = signal_;
    }

    void terminate() override {
        if (pid_ <= 0 || group_terminated_.exchange(true))
            return;
        kill_process_group(pid_);
    }
    bool terminate_descendants() override {
        terminate();
        return pid_ > 0;
    }

    void cancel_output() override {
        // POSIX capture runs on the owner loop, which removes its registration
        // before closing these handles. There is no concurrent blocking reader.
        output_read_.reset();
        input_write_.reset();
    }

    int output_fd() const override {
        const int read_fd = output_read_.valid() ? output_read_.get() : input_write_.get();
        return tty_ ? read_fd : output_read_.get();
    }

private:
    bool wait_for_output_readable(int read_fd) {
        if (!tty_) {
            if (!readable_now(read_fd)) {
                wait_until_readable(read_fd);
            }
            return false;
        }

        for (;;) {
            bool readable = false;
            if (posix_fd::poll_readable_or_hangup(read_fd, PTY_READ_POLL_INTERVAL_MS, &readable)
                != 0) {
                throw std::runtime_error(errno_error::operation_failed("poll", errno));
            }
            if (readable) {
                return false;
            }
            if (!output_may_resume()) {
                return true;
            }
        }
    }

    bool output_may_resume() {
        BasicLockGuard lock(exit_status_mutex_);
        int ignored_exit_code = 0;
        int ignored_signal = 0;
        return !poll_exit_locked(&ignored_exit_code, &ignored_signal);
    }

    bool poll_exit_locked(int* exit_code, int* signal) {
        // Consuming wait status and publishing the cache must be one operation.
        // A competing PTY reader must not replace a real status with ECHILD's
        // fallback after another observer has already reaped this process.
        if (reaped_) {
            *exit_code = exit_code_;
            *signal = signal_;
            return true;
        }
        int status = 0;
        if (!poll_posix_child_exit(pid_, &status)) {
            return false;
        }
        record_exit_status(status, &exit_code_, &signal_);
        reaped_ = true;
        *exit_code = exit_code_;
        *signal = signal_;
        return true;
    }

    std::atomic<bool> group_terminated_{false};
    pid_t pid_;
    bool tty_;
    UniqueFd input_write_;
    UniqueFd output_read_;
    BasicMutex exit_status_mutex_;
    CanonicalTextFilter canonical_filter_;
    ControlSequenceFilter terminal_filter_;
    std::string pending_terminal_response_;
    unsigned long stdin_timeout_ms_;
    bool reaped_;
    int exit_code_;
    int signal_;
};

} // namespace

bool process_session_supports_pty() {
    static const bool supported = []() {
        try {
            PosixPtyPair pair = create_posix_pty();
            verify_posix_pty_launch_setup(pair);
            return pair.master.valid() && !pair.slave_path.empty();
        } catch (const std::exception& ex) {
            log_message(
                LOG_WARN,
                "process_session",
                std::string("POSIX PTY probe failed; tty support disabled: ") + ex.what()
            );
            return false;
        }
    }();
    return supported;
}

std::unique_ptr<ProcessSession> ProcessSession::launch(
    const std::string& command,
    const std::string& workdir,
    const std::string& shell,
    const std::string& windows_posix_root,
    bool login,
    bool tty,
    unsigned long stdin_write_timeout_ms
) {
    const std::vector<std::string> argv = platform::shell_argv(shell, login, command);
    ExecEnvironment exec_environment = build_exec_environment_values(shell, windows_posix_root);
    exec_environment.refresh_pointers();
    const std::vector<char*> exec_argv = build_exec_argv(argv);
    const std::string executable_path = resolve_exec_path(argv[0], exec_environment);

    if (tty) {
        PosixPtyPair pty = create_posix_pty();
        const pid_t pid = posix_process::fork_process();
        if (pid < 0) {
            throw std::runtime_error(errno_error::operation_failed("fork", errno));
        }

        if (pid == 0) {
            if (posix_process::create_session() < 0) {
                _exit(126);
            }
            const int slave_fd = posix_fd::open_path(pty.slave_path.c_str(), O_RDWR);
            if (slave_fd < 0) {
                _exit(126);
            }
            if (configure_pty_slave_terminal_modules(slave_fd) != nullptr) {
                _exit(126);
            }
            posix_fd::make_controlling_terminal_best_effort(slave_fd);
            // DragonFly rejects TIOCSWINSZ on the master until the slave side is open.
            if (!posix_fd::set_pty_window_size(slave_fd, DEFAULT_PTY_ROWS, DEFAULT_PTY_COLS)) {
                _exit(126);
            }
            if (posix_fd::dup_to(slave_fd, STDIN_FILENO) < 0
                || posix_fd::dup_to(slave_fd, STDOUT_FILENO) < 0
                || posix_fd::dup_to(slave_fd, STDERR_FILENO) < 0) {
                _exit(126);
            }
            if (slave_fd > STDERR_FILENO) {
                posix_fd::close_ignoring_errors(slave_fd);
            }
            pty.master.reset();
            exec_shell_child(exec_argv, executable_path, exec_environment, workdir);
        }

        return std::unique_ptr<ProcessSession>(new PosixProcessSession(
            pid,
            true,
            std::move(pty.master),
            UniqueFd(),
            stdin_write_timeout_ms
        ));
    }

    PosixPipePair stdout_pipe = create_posix_pipe("pipe(stdout)");
    UniqueFd stdin_null = open_dev_null_read();

    const pid_t pid = posix_process::fork_process();
    if (pid < 0) {
        throw std::runtime_error(errno_error::operation_failed("fork", errno));
    }

    if (pid == 0) {
        if (posix_process::set_process_group(0, 0) != 0) {
            _exit(126);
        }
        if (posix_fd::dup_to(stdin_null.get(), STDIN_FILENO) < 0
            || posix_fd::dup_to(stdout_pipe.write_end.get(), STDOUT_FILENO) < 0
            || posix_fd::dup_to(stdout_pipe.write_end.get(), STDERR_FILENO) < 0) {
            _exit(126);
        }

        stdin_null.reset();
        stdout_pipe.read_end.reset();
        stdout_pipe.write_end.reset();
        exec_shell_child(exec_argv, executable_path, exec_environment, workdir);
    }

    posix_process::set_process_group(pid, pid);
    stdin_null.reset();
    stdout_pipe.write_end.reset();

    return std::unique_ptr<ProcessSession>(new PosixProcessSession(
        pid,
        false,
        UniqueFd(),
        std::move(stdout_pipe.read_end),
        stdin_write_timeout_ms
    ));
}

#ifdef REMOTE_EXEC_CPP_TESTING
void set_process_session_test_exit_poll_delay_ms(unsigned long delay_ms) {
    g_test_exit_poll_delay_ms.store(delay_ms);
}
#endif

#endif
