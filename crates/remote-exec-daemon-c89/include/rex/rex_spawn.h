#ifndef REX_SPAWN_H
#define REX_SPAWN_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"
#include "rex/rex_block.h"
#include "rex/rex_source.h"

typedef struct rex_spawner rex_spawner;
typedef struct rex_proc rex_proc;

typedef struct {
    const char *shell;
    const char *command;
    int login;
    const char *workdir;
    const char *const *env;
    rex_u32 stdin_timeout_ms;
    rex_u32 spawn_timeout_ms;
    /* Required capture source. The native process retains a reference until
       its workers and waiter have stopped accessing it. */
    rex_source *source;
} rex_spawn_req;

rex_result rex_spawner_open(rex_spawner **out, rex_error *err);
void rex_spawner_close(rex_spawner *spawner);
/* Must be called on the event-loop owner. Returns true while unreaped
   children remain. */
int rex_spawner_reap(void *ctx);

/* On success, *out owns the process handle used by the stop/stdin APIs.
   POSIX and OS/2: spawn must run on the spawner owner thread. A call from
   another thread is logged and returns REX_ERR_INVALID. */
rex_result rex_spawn(
    rex_spawner *spawner,
    rex_block_pool *blocks,
    const rex_spawn_req *req,
    rex_u64 token,
    rex_proc **out,
    rex_error *err
);
rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err);
void rex_stdin_close(rex_proc *proc);
void rex_proc_interrupt(rex_proc *proc);
void rex_proc_kill(rex_proc *proc);
void rex_proc_finish_output(rex_proc *proc);
void rex_proc_release_retired(rex_proc *proc);
void rex_proc_release(rex_proc *proc);

/* Internal same-binary mode used by the OS/2 A1 spawn helper. */
int rex_spawn_helper(int argc, char **argv);

#if defined(REX_OS2_TEST)
void rex_spawn_test_fail_watchdog(int enabled);
void rex_os2_test_fail_loop_event(int enabled);
void rex_os2_test_fail_spawner_mutex(int enabled);
#define REX_OS2_TEST_FAIL_NONE 0
#define REX_OS2_TEST_FAIL_EXEC_PGM 1
#define REX_OS2_TEST_FAIL_CREATE_PIPE 2
#define REX_OS2_TEST_FAIL_READ 3
#define REX_OS2_TEST_FAIL_WRITE 4
#define REX_OS2_TEST_FAIL_WAIT_CHILD 5
#define REX_OS2_TEST_FAIL_THREAD 6
#define REX_OS2_TEST_FAIL_NP_CONNECT_THREAD 7
#define REX_OS2_TEST_FAIL_NP_CLIENT_THREAD 8
#define REX_OS2_TEST_FAIL_HANDLE_STATE 9
#define REX_OS2_TEST_INTERRUPT_NONE 0
#define REX_OS2_TEST_INTERRUPT_READ 1
#define REX_OS2_TEST_INTERRUPT_WRITE 2
#define REX_OS2_TEST_INTERRUPT_WAIT_CHILD 3
#define REX_OS2_TEST_INTERRUPT_STOP_READ 4
#define REX_OS2_TEST_INTERRUPT_STOP_WRITE 5
#define REX_OS2_TEST_INTERRUPT_STATUS_READ 6
#define REX_OS2_TEST_INTERRUPT_STOP_STATUS_READ 7
void rex_os2_test_fail_api(int which);
void rex_os2_test_fail_waiter(int enabled);
void rex_os2_test_reap_proc(rex_proc *proc);
void rex_os2_test_interrupt_api(int which);
unsigned rex_os2_test_interrupt_count(void);
#endif

#if defined(REX_PORT_TEST)
void rex_spawn_test_delay_ms(unsigned ms);
#endif

#endif
