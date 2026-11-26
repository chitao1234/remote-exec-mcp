#pragma once
#include "platform/platform_macro.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX

#include <functional>
#include <memory>
#include <sys/types.h>

#include "exec/process_session.h"

struct PosixChildRecord;
using PosixChild = std::shared_ptr<PosixChildRecord>;

// Initialize notification resources before fork can create an owned process.
void prepare_posix_child_reaper();
// The registry retains this native child until one reaper has collected its
// result. All observers share that immutable result rather than consuming it.
PosixChild register_posix_child(pid_t pid);
bool poll_posix_child_exit(const PosixChild& child, ProcessExitResult* result);
ProcessExitResult wait_posix_child_exit(const PosixChild& child);
void observe_posix_child_exit(
    const PosixChild& child,
    const std::function<void(const ProcessExitResult&)>& observer
);
bool interrupt_posix_child(const PosixChild& child);
// Exit observers hand results to their owner; they must not synchronously wait
// for this same record. wait/stop join their notification handoff as well.
// Explicit abnormal stop only. Joins one TERM/KILL operation and root reap.
// Once a normal exit was reaped, this cannot signal the old PID/process group.
void stop_posix_child(const PosixChild& child);

#endif
