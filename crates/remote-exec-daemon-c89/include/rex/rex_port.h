#ifndef REX_PORT_H
#define REX_PORT_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"
#include "rex/rex_block.h"
#include "rex/rex_log.h"

struct rex_port;
typedef struct rex_port rex_port;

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
    /* Zero keeps capture unlimited. Otherwise readers admit at most this
       many encoded bytes beyond their highest submitted output offset. */
    rex_u32 output_window_bytes;
} rex_spawn_req;

typedef enum {
    REX_EVENT_NONE = 0,
    REX_EVENT_SPAWNED,
    REX_EVENT_OUTPUT,
    REX_EVENT_OUTPUT_EOF,
    REX_EVENT_STDIN_DONE,
    REX_EVENT_EXIT,
    REX_EVENT_ERROR
} rex_event_type;

typedef struct {
    rex_event_type type;
    rex_u64 token;
    rex_proc *proc;
    rex_block *block;
    rex_size len;
    int code;
    int signal;
    rex_result result;
} rex_event;

rex_result rex_port_open(rex_port **out, rex_error *err);
void rex_port_close(rex_port *port);
/* Returns the running module's full path when the platform can provide it. */
rex_result rex_port_self_path(char *path, rex_size capacity, rex_error *err);
const char *rex_port_name(const rex_port *port);
rex_u64 rex_port_now_ms(rex_port *port);
void rex_port_set_log_level(rex_port *port, rex_log_level level);
/* Port workers allocate event blocks from this core-owned pool. */
void rex_port_set_block_pool(rex_port *port, rex_block_pool *pool);
/* Thread-safe from port workers. The event is copied; event->block ownership
   moves to the loop. Producers must be stopped before rex_port_close(). */
rex_result rex_port_post_event(rex_port *port, const rex_event *event, rex_error *err);
/* Wake rex_port_wait_event() without queuing an event. */
void rex_port_wake(rex_port *port);
/* Non-zero after SIGTERM/SIGINT; the runtime stops gracefully. */
int rex_port_stop_requested(const rex_port *port);
/* Submission releases capture space; dequeueing an event only transfers its
   bytes into replay and must not release that space. The high water is
   monotonic so replaying older history cannot grant credit twice. */
void rex_proc_output_advance(rex_proc *proc, rex_u64 submitted_offset);
void rex_proc_output_consumed(rex_proc *proc, rex_size len);
/* Sticky capture failure, visible after all earlier accepted OUTPUT events
   have been consumed. Does not depend on allocating another error event. */
rex_bool rex_proc_output_failed(rex_proc *proc);

/* Internal same-binary mode used by the OS/2 A1 spawn helper. */
int rex_spawn_helper(int argc, char **argv);

#if defined(REX_OS2_TEST)
void rex_port_test_fail_watchdog(int enabled);
#endif

#if defined(REX_PORT_TEST)
rex_size rex_port_test_event_capacity(const rex_port *port);
#endif
#if defined(REX_PORT_TEST) || defined(REX_OS2_TEST)
void rex_port_test_fail_output_posts(rex_port *port, unsigned count);
#endif

/* On success, *out owns the process handle used by the stop/stdin APIs. */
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
