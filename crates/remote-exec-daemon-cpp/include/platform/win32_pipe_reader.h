#pragma once
#include "platform/platform_macro.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include <algorithm>
#include <atomic>
#include <exception>
#include <sstream>
#include <stdexcept>
#include <string>

#include <windows.h>

#include "core/exception_message.h"
#include "core/logging.h"
#include "platform/win32_dynamic.h"
#include "platform/win32_error.h"
#include "platform/win32_scoped.h"

namespace remote_exec_win32 {

struct PipeCancellation {
    struct IoStatusBlock {
        union {
            LONG status;
            PVOID pointer;
        };
        ULONG_PTR information;
    };
    typedef BOOL(WINAPI* CancelIoFn)(HANDLE);
    typedef LONG(NTAPI* NtCancelIoFileFn)(HANDLE, IoStatusBlock*);

    CancelIoFn cancel_io = nullptr;
    NtCancelIoFileFn cancel_native = nullptr;

    static PipeCancellation available() {
        PipeCancellation result;
        const HMODULE kernel = GetModuleHandleA("kernel32.dll");
        if (kernel)
            result.cancel_io = proc_address_as<CancelIoFn>(GetProcAddress(kernel, "CancelIo"));
        const HMODULE native = GetModuleHandleA("ntdll.dll");
        if (native)
            result.cancel_native =
                proc_address_as<NtCancelIoFileFn>(GetProcAddress(native, "NtCancelIoFile"));
        return result;
    }

    bool supported() const { return cancel_io || cancel_native; }

    std::string request(HANDLE pipe) const {
        if (cancel_io) {
            if (cancel_io(pipe))
                return {};
            const DWORD error = GetLastError();
            return error_message_from_code("CancelIo(exec output)", error);
        }
        IoStatusBlock status = {};
        const LONG result = cancel_native(pipe, &status);
        if (result >= 0)
            return {};
        std::ostringstream message;
        message << "NtCancelIoFile(exec output) failed: NTSTATUS=0x" << std::hex
                << static_cast<ULONG>(result) << " IOSB.Status=0x"
                << static_cast<ULONG>(status.status);
        return message.str();
    }
};

// The issuing reader owns the buffer, OVERLAPPED and pending I/O. Other threads
// only signal cancel(); the reader cancels and collects that original operation.
class CancellablePipeReader {
public:
    explicit CancellablePipeReader(PipeCancellation cancellation = PipeCancellation::available())
        : ready_(CreateEvent(nullptr, TRUE, FALSE, nullptr)), cancellation_(cancellation) {
        if (!ready_.valid())
            throw std::runtime_error(last_error_message("CreateEvent(exec output ready)"));
        cancelled_.reset(CreateEvent(nullptr, TRUE, FALSE, nullptr));
        if (!cancelled_.valid())
            throw std::runtime_error(last_error_message("CreateEvent(exec output cancel)"));
        operation_.hEvent = ready_.get();
    }
    void cancel() {
        interest_.store(Interest::Abandon);
        SetEvent(cancelled_.get());
    }
    void request_finish() {
        auto expected = Interest::Capture;
        if (interest_.compare_exchange_strong(expected, Interest::Finish))
            SetEvent(cancelled_.get());
    }
    void finish(HANDLE pipe) {
        cancel();
        try {
            (void)finish_cancel(pipe);
        } catch (...) {
            // This is physical release after capture ended, not another result
            // publication. The pending operation was collected before throwing.
            REMOTE_EXEC_CPP_LOG(
                LOG_WARN,
                "exec_output_cleanup",
                exception_message(std::current_exception())
            );
        }
    }
    bool cancelled() const { return interest_.load() == Interest::Abandon; }
    bool finishing() const { return interest_.load() == Interest::Finish; }
    HANDLE cancellation_event() const { return cancelled_.get(); }
#ifdef REMOTE_EXEC_CPP_TESTING
    HANDLE completion_event_for_test() const { return ready_.get(); }
#endif

    std::string read(HANDLE pipe, DWORD timeout, bool* eof) {
        *eof = false;
        if (!cancellation_.supported())
            throw std::runtime_error(
                "exec output requires CancelIo or NtCancelIoFile for overlapped cancellation"
            );
        for (;;) {
            if (cancelled())
                return finish_cancel(pipe);
            if (failure_)
                std::rethrow_exception(failure_);
            if (interest_.load() == Interest::Finish && !tail_selected_) {
                // This thread owns the original I/O and buffer. Settle it before
                // taking the one finite snapshot; completion bytes aren't in it.
                if (!ResetEvent(cancelled_.get()))
                    throw std::runtime_error(last_error_message("ResetEvent(exec output finish)"));
                if (cancelled())
                    return finish_cancel(pipe);
                auto completed = finish_cancel(pipe);
                try {
                    select_tail(pipe);
                } catch (...) {
                    if (completed.empty())
                        throw;
                    // The completed read already removed these bytes from the
                    // pipe. Deliver them before reporting the snapshot failure.
                    failure_ = std::current_exception();
                    return completed;
                }
                if (!completed.empty()) {
                    *eof = tail_remaining_ == 0U;
                    return completed;
                }
            }
            if (tail_selected_ && tail_remaining_ == 0U) {
                *eof = true;
                return {};
            }
            if (!pending_) {
                DWORD limit = sizeof(buffer_);
                if (tail_selected_) {
                    // Older NPFS can report the original queued write size
                    // after a partial read. The selected count caps work; it
                    // does not authorize waiting for bytes which are gone.
                    tail_remaining_ = std::min(tail_remaining_, available_bytes(pipe));
                    if (!tail_remaining_) {
                        *eof = true;
                        return {};
                    }
                    limit = std::min<DWORD>(limit, tail_remaining_);
                }
                if (!ResetEvent(ready_.get()))
                    throw std::runtime_error(last_error_message("ResetEvent(exec output ready)"));
                DWORD received = 0U;
                if (ReadFile(pipe, buffer_, limit, &received, &operation_))
                    return collected(received, eof);
                const DWORD error = GetLastError();
                if (closed_pipe(error)) {
                    *eof = true;
                    return {};
                }
                if (error != ERROR_IO_PENDING)
                    throw std::runtime_error(
                        error_message_from_code("ReadFile(exec output)", error)
                    );
                pending_ = true;
                if (tail_selected_) {
                    // A final read may race native availability. Settle it
                    // without waiting for a future writer, preserving a read
                    // which has already completed.
                    const auto completed = finish_cancel(pipe);
                    if (completed.empty()) {
                        tail_remaining_ = 0U;
                        *eof = true;
                        return {};
                    }
                    tail_remaining_ -= static_cast<DWORD>(completed.size());
                    *eof = tail_remaining_ == 0U;
                    return completed;
                }
            }
            HANDLE events[] = {cancelled_.get(), ready_.get()};
            const DWORD ready = WaitForMultipleObjects(2U, events, FALSE, timeout);
            if (ready == WAIT_TIMEOUT)
                return {};
            if (ready == WAIT_OBJECT_0)
                continue;
            if (ready != WAIT_OBJECT_0 + 1U) {
                const DWORD error = GetLastError();
                try {
                    (void)finish_cancel(pipe);
                } catch (const std::exception& cleanup) {
                    throw std::runtime_error(
                        error_message_from_code("WaitForMultipleObjects(exec output)", error)
                        + "; collecting pending read: " + cleanup.what()
                    );
                }
                throw std::runtime_error(
                    error_message_from_code("WaitForMultipleObjects(exec output)", error)
                );
            }
            DWORD received = 0U;
            const BOOL completed = GetOverlappedResult(pipe, &operation_, &received, TRUE);
            const DWORD error = completed ? ERROR_SUCCESS : GetLastError();
            pending_ = false;
            if (!completed) {
                if (closed_pipe(error)) {
                    *eof = true;
                    return {};
                }
                throw std::runtime_error(
                    error_message_from_code("GetOverlappedResult(exec output)", error)
                );
            }
            return collected(received, eof);
        }
    }

    // Win9x has synchronous anonymous pipes. Peek bounds each read without
    // allocating the whole available tail or waiting for future descendant data.
    std::string read_available(HANDLE pipe, bool* eof) {
        *eof = false;
        if (cancelled())
            return {};
        if (interest_.load() == Interest::Finish && !tail_selected_)
            select_tail(pipe);
        DWORD available = available_bytes(pipe, eof);
        if (tail_selected_) {
            tail_remaining_ = std::min(tail_remaining_, available);
            available = tail_remaining_;
        }
        if (!available) {
            *eof = *eof || tail_selected_;
            return {};
        }
        DWORD received = 0U;
        if (!ReadFile(
                pipe,
                buffer_,
                std::min<DWORD>(sizeof(buffer_), available),
                &received,
                nullptr
            )) {
            const DWORD error = GetLastError();
            if (closed_pipe(error)) {
                *eof = true;
                return {};
            }
            throw std::runtime_error(error_message_from_code("ReadFile(exec output)", error));
        }
        return collected(received, eof);
    }

private:
    enum class Interest { Capture, Finish, Abandon };

    static DWORD available_bytes(HANDLE pipe, bool* eof = nullptr) {
        DWORD available = 0U;
        if (!PeekNamedPipe(pipe, nullptr, 0U, nullptr, &available, nullptr)) {
            const DWORD error = GetLastError();
            if (closed_pipe(error)) {
                if (eof)
                    *eof = true;
                return 0U;
            }
            throw std::runtime_error(error_message_from_code("PeekNamedPipe(exec output)", error));
        }
        return available;
    }
    void select_tail(HANDLE pipe) {
        tail_remaining_ = available_bytes(pipe);
        tail_selected_ = true;
    }
    std::string collected(DWORD received, bool* eof) {
        if (tail_selected_)
            tail_remaining_ -= received;
        *eof = received == 0U || (tail_selected_ && tail_remaining_ == 0U);
        return std::string(buffer_, received);
    }

    static bool closed_pipe(DWORD error) {
        return error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA
               || error == ERROR_PIPE_NOT_CONNECTED;
    }

    std::string finish_cancel(HANDLE pipe) {
        if (!pending_)
            return {};
        DWORD received = 0U;
        BOOL completed = GetOverlappedResult(pipe, &operation_, &received, FALSE);
        DWORD error = completed ? ERROR_SUCCESS : GetLastError();
        std::string cancellation_failure;
        if (!completed && error == ERROR_IO_INCOMPLETE) {
            cancellation_failure = cancellation_.request(pipe);
            if (!cancellation_failure.empty())
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "exec_output",
                    cancellation_failure + "; waiting for the original read to release its buffer"
                );
            // Even a failed cancellation request cannot release storage which
            // the kernel still owns. Collect the original I/O before returning.
            completed = GetOverlappedResult(pipe, &operation_, &received, TRUE);
            error = completed ? ERROR_SUCCESS : GetLastError();
        }
        pending_ = false;
        if (!completed && error != ERROR_OPERATION_ABORTED && !closed_pipe(error)) {
            auto message =
                error_message_from_code("GetOverlappedResult(exec output cancel)", error);
            if (!cancellation_failure.empty())
                message += "; " + cancellation_failure;
            throw std::runtime_error(message);
        }
        // Completion may have won the cancellation race. Its bytes remain
        // valid, and an unsuccessful cancel request must not discard them.
        return completed ? std::string(buffer_, received) : std::string();
    }

    UniqueHandle ready_;
    UniqueHandle cancelled_;
    PipeCancellation cancellation_;
    OVERLAPPED operation_{};
    char buffer_[16384];
    bool pending_ = false;
    std::atomic<Interest> interest_{Interest::Capture};
    // Reader-owned raw-byte cutoff. Neither later writes nor finish requests
    // increase it; abandonment remains independently observable during drain.
    bool tail_selected_ = false;
    DWORD tail_remaining_ = 0U;
    std::exception_ptr failure_;
};

} // namespace remote_exec_win32

#endif
