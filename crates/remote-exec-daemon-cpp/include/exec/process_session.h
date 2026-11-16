#pragma once

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>

class ProcessStdinClosedError : public std::runtime_error {
public:
    explicit ProcessStdinClosedError(const std::string& message) : std::runtime_error(message) {}
};

class ProcessStdinWriteTimeoutError : public std::runtime_error {
public:
    explicit ProcessStdinWriteTimeoutError(const std::string& message)
        : std::runtime_error(message) {}
};

class ProcessPtyResizeUnsupportedError : public std::runtime_error {
public:
    explicit ProcessPtyResizeUnsupportedError(const std::string& message)
        : std::runtime_error(message) {}
};

class ProcessSession {
public:
    virtual ~ProcessSession() {}

    ProcessSession(const ProcessSession&) = delete;
    ProcessSession& operator=(const ProcessSession&) = delete;

    static std::unique_ptr<ProcessSession> launch(
        const std::string& command,
        const std::string& workdir,
        const std::string& shell,
        const std::string& windows_posix_root,
        bool login,
        bool tty,
        unsigned long stdin_write_timeout_ms
    );

    // Owns OS-specific process handles, stdio/PTY handles, process waiting,
    // and termination mechanics. Callers own daemon session identity and
    // output-drain policy; backends should not mutate the session map.
    virtual void write_stdin(const std::string& chars) = 0;
    // Nonblocking input used by the POSIX session loop. Zero means WouldBlock.
    virtual std::size_t write_stdin_some(const char*, std::size_t) { return 0U; }
    virtual int input_fd() const { return -1; }
    virtual void resize_pty(unsigned short rows, unsigned short cols) = 0;
    virtual std::string read_output(bool block, bool* eof, std::string* carry) = 0;
    virtual std::string flush_carry(std::string* carry) = 0;
    virtual bool has_exited(int* exit_code, int* signal) = 0;
    virtual void wait_for_exit(int* exit_code, int* signal) = 0;
    virtual void terminate() = 0;
    virtual bool terminate_descendants() { return false; }
    // Explicit abandonment only: wake a blocking reader without depending on
    // EOF from inherited writers. The caller cancels its capture interest first
    // and joins the actual reader before destroying this backend.
    virtual void cancel_output() = 0;
    // Descriptor that becomes readable when output is available, or -1 when
    // the platform cannot expose a pollable descriptor (Windows pipes/winpty).
    virtual int output_fd() const { return -1; }

protected:
    ProcessSession() {}
};

bool process_session_supports_pty();

#if !defined(_WIN32) && defined(REMOTE_EXEC_CPP_TESTING)
void set_process_session_test_exit_poll_delay_ms(unsigned long delay_ms);
#endif

#if defined(_WIN32) && defined(REMOTE_EXEC_CPP_TESTING)
std::string windows_process_command_line_for_test(
    const std::string& command,
    const std::string& shell,
    bool login
);
unsigned long windows_pipe_creation_flags_for_test(unsigned long environment_flags);
void set_windows_missing_pipe_eof_for_test(bool enabled);
#endif
