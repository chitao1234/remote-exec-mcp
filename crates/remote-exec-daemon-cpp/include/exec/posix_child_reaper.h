#pragma once

#ifndef _WIN32
#include <sys/types.h>

void install_posix_child_reaper();
void shutdown_posix_child_reaper();
void register_posix_child(pid_t pid);
bool poll_posix_child_exit(pid_t pid, int* status);
bool wait_posix_child_exit(pid_t pid, int* status);
bool wait_posix_child_exit_event(pid_t pid, int* status);

#endif
