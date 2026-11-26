#pragma once
#include "platform/platform_macro.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include <windows.h>

namespace win32_process_tree {

// Waits for actual exit using a stable owned process handle; repeated calls
// after exit do not issue TerminateProcess again.
bool terminate_and_wait(HANDLE process);
bool process_tree_snapshot_supported();
bool terminate_process_descendants(DWORD root_pid);

} // namespace win32_process_tree

#endif
