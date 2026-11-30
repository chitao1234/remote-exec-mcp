#ifndef REX_PORT_H
#define REX_PORT_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"
#include "rex/rex_block.h"
#include "rex/rex_log.h"
#include "rex/rex_source.h"

struct rex_proc;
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

typedef struct {
    rex_u64 token;
    rex_source *source;
} rex_event;

rex_result rex_port_open(rex_port **out, rex_error *err);
void rex_port_close(rex_port *port);
rex_result rex_port_self_path(char *path, rex_size capacity, rex_error *err);
const char *rex_port_name(const rex_port *port);
rex_u64 rex_port_now_ms(rex_port *port);
void rex_port_set_log_level(rex_port *port, rex_log_level level);
/* Reader scratch blocks, independent of retained output storage. */
void rex_port_set_block_pool(rex_port *port, rex_block_pool *pool);
rex_source_queue *rex_port_sources(rex_port *port);
void rex_port_wake(rex_port *port);
int rex_port_stop_requested(const rex_port *port);

/* Internal same-binary mode used by the OS/2 A1 spawn helper. */
int rex_spawn_helper(int argc, char **argv);

#if defined(REX_OS2_TEST)
void rex_port_test_fail_watchdog(int enabled);
#endif

/* On success, *out owns the process handle used by the stop/stdin APIs. */
/* POSIX: spawn and event polling must remain on the thread that opened port;
   that thread owns child reaping on LinuxThreads and newer pthread runtimes. */
rex_result rex_spawn(
    rex_port *port,
    const rex_spawn_req *req,
    rex_u64 token,
    rex_proc **out,
    rex_error *err
);
rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err);
void rex_stdin_close(rex_proc *proc);
/* Ask a non-PTY process to stop its current foreground work. */
void rex_proc_interrupt(rex_proc *proc);
void rex_proc_kill(rex_proc *proc);
/* Finish capture after the process exit has been observed. The reader drains
   currently available bytes and then reports EOF, without waiting for
   inherited pipe writers. */
void rex_proc_finish_output(rex_proc *proc);
/* Release a session whose process has already exited; do not signal it. */
void rex_proc_release_retired(rex_proc *proc);
void rex_proc_release(rex_proc *proc);

int rex_port_poll_event(rex_port *port, rex_event *event);
int rex_port_wait_event(rex_port *port, rex_event *event, rex_u32 timeout_ms);
void rex_port_log_line(rex_port *port, rex_log_level level, const char *line);

#endif
