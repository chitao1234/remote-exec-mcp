#include "runtime/shutdown_wait.h"

#include <stdexcept>
#include <string>

#include "core/logging.h"
#include "platform/win32_scoped.h"

namespace {

struct State {
    State() : requested(CreateEvent(nullptr, TRUE, FALSE, nullptr)), completed() {
        if (!requested.valid())
            throw std::runtime_error(
                "failed to create console shutdown request event: Win32 error "
                + std::to_string(GetLastError())
            );
        completed.reset(CreateEvent(nullptr, TRUE, FALSE, nullptr));
        if (!completed.valid())
            throw std::runtime_error(
                "failed to create console shutdown completion event: Win32 error "
                + std::to_string(GetLastError())
            );
    }

    UniqueHandle requested;
    UniqueHandle completed;
};

State& state() {
    // Unregistering a handler does not join callbacks already running. These
    // events live until process exit; callbacks never touch runtime objects.
    static State* const value = new State();
    return *value;
}

BOOL WINAPI handle(DWORD event) {
    switch (event) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        break;
    default:
        return FALSE;
    }
    State& signals = state();
    if (!SetEvent(signals.requested.get()))
        return FALSE;
    // Windows may terminate the process as soon as a close/logoff/shutdown
    // callback returns. Wait for all run_server resources to finish, subject to
    // the OS's deadline; merely requesting loop shutdown is not completion.
    return WaitForSingleObject(signals.completed.get(), INFINITE) == WAIT_OBJECT_0;
}

} // namespace

ShutdownWait::ShutdownWait() {
    State& signals = state();
    if (!ResetEvent(signals.requested.get()) || !ResetEvent(signals.completed.get())
        || !SetConsoleCtrlHandler(handle, TRUE))
        throw std::runtime_error(
            "failed to register console shutdown handler: Win32 error "
            + std::to_string(GetLastError())
        );
}

ShutdownWait::~ShutdownWait() {
    SetEvent(state().completed.get());
    SetConsoleCtrlHandler(handle, FALSE);
}

bool ShutdownWait::install_signal_handlers() {
    return true;
}

void ShutdownWait::wait() {
    if (WaitForSingleObject(state().requested.get(), INFINITE) != WAIT_OBJECT_0) {
        const auto error = GetLastError();
        REMOTE_EXEC_CPP_LOG(
            LOG_ERROR,
            "server",
            "waiting for console shutdown failed: Win32 error " + std::to_string(error)
        );
    }
}

void ShutdownWait::wake() {
    SetEvent(state().requested.get());
}

#ifdef REMOTE_EXEC_CPP_TESTING
namespace console_shutdown_testing {

BOOL dispatch(DWORD event) {
    return handle(event);
}

DWORD wait_for_request(DWORD timeout_ms) {
    return WaitForSingleObject(state().requested.get(), timeout_ms);
}

} // namespace console_shutdown_testing
#endif
