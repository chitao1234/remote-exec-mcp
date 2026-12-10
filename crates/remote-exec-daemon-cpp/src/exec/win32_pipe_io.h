#pragma once
#include "platform/platform_macro.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include <algorithm>
#include <stdexcept>
#include <string>

#include <windows.h>

#include "core/logging.h"
#include "exec/process_session.h"
#include "platform/win32_error.h"
#include "platform/win32_pipe_reader.h"

// Returns true when a pipe read/write failed because the peer closed the pipe
// (or the pipe was never connected).
inline bool is_win32_pipe_closed_error(DWORD error) {
    return error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA
           || error == ERROR_PIPE_NOT_CONNECTED;
}

// The issuing worker owns the write, its buffer and its native completion.
// The session loop can request a stop by signaling cancelled.
inline void write_cancellable_pipe(
    HANDLE pipe,
    HANDLE cancelled,
    const std::string& text,
    const remote_exec_win32::PipeCancellation& cancellation
) {
    if (!cancellation.supported())
        throw std::runtime_error("exec stdin requires native overlapped cancellation");
    UniqueHandle ready(CreateEvent(nullptr, TRUE, FALSE, nullptr));
    if (!ready.valid())
        throw std::runtime_error(last_error_message("CreateEvent(exec stdin ready)"));

    const HANDLE events[] = {cancelled, ready.get()};
    std::size_t offset = 0U;
    while (offset < text.size()) {
        if (WaitForSingleObject(cancelled, 0U) == WAIT_OBJECT_0)
            throw ProcessStdinWriteTimeoutError("stdin write was cancelled");
        if (!ResetEvent(ready.get()))
            throw std::runtime_error(last_error_message("ResetEvent(exec stdin ready)"));
        OVERLAPPED operation = {};
        operation.hEvent = ready.get();
        const auto count =
            static_cast<DWORD>(std::min<std::size_t>(text.size() - offset, MAXDWORD));
        DWORD written = 0U;
        if (!WriteFile(pipe, text.data() + offset, count, &written, &operation)) {
            DWORD error = GetLastError();
            if (error == ERROR_IO_PENDING) {
                const DWORD result = WaitForMultipleObjects(2U, events, FALSE, INFINITE);
                if (result != WAIT_OBJECT_0 + 1U) {
                    const DWORD wait_error = result == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
                    std::string failure;
                    try {
                        failure = cancellation.request(pipe);
                    } catch (...) {
                        (void)GetOverlappedResult(pipe, &operation, &written, TRUE);
                        throw;
                    }
                    // The kernel may still own the buffer after CancelIo.
                    (void)GetOverlappedResult(pipe, &operation, &written, TRUE);
                    if (!failure.empty())
                        REMOTE_EXEC_CPP_LOG(LOG_WARN, "exec_input", failure);
                    if (result == WAIT_OBJECT_0)
                        throw ProcessStdinWriteTimeoutError("stdin write was cancelled");
                    throw std::runtime_error(
                        error_message_from_code("WaitForMultipleObjects(exec stdin)", wait_error)
                    );
                }
                if (GetOverlappedResult(pipe, &operation, &written, TRUE))
                    error = ERROR_SUCCESS;
                else
                    error = GetLastError();
            }
            if (is_win32_pipe_closed_error(error))
                throw ProcessStdinClosedError("stdin is closed");
            if (error != ERROR_SUCCESS)
                throw std::runtime_error(error_message_from_code("WriteFile(exec stdin)", error));
        }
        if (!written)
            throw std::runtime_error("WriteFile(exec stdin) wrote zero bytes");
        offset += written;
    }
}

#endif
