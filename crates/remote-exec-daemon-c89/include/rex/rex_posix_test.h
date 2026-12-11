#ifndef REX_POSIX_TEST_H
#define REX_POSIX_TEST_H

#include "rex/rex_platform.h"

#if defined(REX_PORT_TEST) && defined(REX_PLATFORM_POSIX)
#define REX_POSIX_SPAWN_FAIL_NONE 0
#define REX_POSIX_SPAWN_FAIL_PIPE 1
#define REX_POSIX_SPAWN_FAIL_FORK 2
#define REX_POSIX_SPAWN_FAIL_PTHREAD_CREATE 3
#define REX_POSIX_SPAWN_FAIL_ALLOC 4
#define REX_POSIX_SPAWN_FAIL_MUTEX 5
#define REX_POSIX_SPAWN_FAIL_CONDITION 6
#define REX_POSIX_SPAWN_FAIL_CLOEXEC 7
#define REX_POSIX_SPAWN_FAIL_NONBLOCKING 8
void rex_posix_spawn_test_fail(int api, unsigned occurrence);
void rex_posix_native_test_fail(int cloexec, unsigned occurrence);
void rex_posix_loop_test_before_poll(void (*hook)(void));
unsigned rex_posix_spawn_test_pipe_count(void);
int rex_posix_spawn_test_pipe_fds_closed(void);
#endif

#endif
