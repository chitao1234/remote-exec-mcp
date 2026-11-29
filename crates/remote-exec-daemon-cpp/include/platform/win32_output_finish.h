#pragma once
#include "platform/platform_macro.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include <windows.h>

#include "core/logging.h"
#include "platform/win32_error.h"

// Once the final scrape has been acknowledged, joining its agent is resource
// release. A failed wait must not replace the command or capture result.
inline void wait_for_windows_output_agent(HANDLE agent) {
    if (WaitForSingleObject(agent, INFINITE) != WAIT_OBJECT_0) {
        const DWORD error = GetLastError();
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "exec_output_cleanup",
            error_message_from_code("WaitForSingleObject(winpty agent)", error)
        );
    }
}

#endif
