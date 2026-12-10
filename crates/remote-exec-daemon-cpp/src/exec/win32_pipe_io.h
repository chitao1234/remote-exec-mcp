#pragma once
#include "platform/platform_macro.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include <windows.h>

#include "platform/win32_error.h"

// Returns true when a pipe read/write failed because the peer closed the pipe
// (or the pipe was never connected).
inline bool is_win32_pipe_closed_error(DWORD error) {
    return error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA
           || error == ERROR_PIPE_NOT_CONNECTED;
}

#endif
