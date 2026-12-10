#pragma once
#include "platform/platform_macro.h"

#include <cstddef>
#include <functional>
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

struct ProcessExitResult {
    int exit_code = 1;
    int signal = 0;
    std::string failure;
    int native_code = 0;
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
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    virtual void write_stdin(const std::string& chars) = 0;
#endif
    // Nonblocking input used by the POSIX session loop. Zero means WouldBlock.
    virtual std::size_t write_stdin_some(const char*, std::size_t) { return 0U; }
    virtual int input_fd() const { return -1; }
    virtual void resize_pty(unsigned short rows, unsigned short cols) = 0;
    virtual std::string read_output(bool block, bool* eof, std::string* carry) = 0;
    virtual std::string flush_carry(std::string* carry) = 0;
    virtual bool has_exited(int* exit_code, int* signal) = 0;
    virtual void wait_for_exit(int* exit_code, int* signal) = 0;
    virtual void cancel_exit_wait() {}
    // Backends with a shared reaper publish its immutable result directly.
    // False selects the caller-owned blocking waiter on legacy Windows.
    virtual bool observe_exit(const std::function<void(const ProcessExitResult&)>&) {
        return false;
    }
    // Normal root-exit drain ends capture, without terminating descendants.
    virtual unsigned long post_exit_drain_ms() const { return 3000UL; }
    // Stop accepting future output after normal grace, then let read_output
    // deliver the selected finite tail through EOF. The physical reader owns
    // pending I/O settlement and tail consumption; other threads only wake it.
    // Producer-backed consoles may instead flush and close their own writer.
    virtual void finish_output() = 0;
    // Only called after physical readers and control work have ended.
    virtual void close_io() { cancel_output(); }
    // Send a soft interrupt where supported. False requests normal termination.
    virtual bool try_interrupt() { return false; }
    virtual void terminate() = 0;
    // Wake a blocking reader for abandonment or capture failure.
    // Normal completion preserves accepted bytes before joining the reader.
    virtual void cancel_output() = 0;
    // Descriptor that becomes readable when output is available, or -1 when
    // the platform cannot expose a pollable descriptor (Windows pipes/winpty).
    virtual int output_fd() const { return -1; }

protected:
    ProcessSession() {}
};

bool process_session_supports_pty();

#if defined(REMOTE_EXEC_CPP_PLATFORM_WIN32) && defined(REMOTE_EXEC_CPP_TESTING)
void set_windows_missing_pipe_eof_for_test(bool enabled);
#endif
