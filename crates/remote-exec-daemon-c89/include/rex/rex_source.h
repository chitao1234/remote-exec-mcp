#ifndef REX_SOURCE_H
#define REX_SOURCE_H

#include "rex/rex_mutex.h"

typedef struct rex_source rex_source;
typedef struct rex_loop rex_loop;
typedef struct rex_source_queue rex_source_queue;

typedef enum {
    REX_CAPTURE_OPEN = 0,
    REX_CAPTURE_EOF,
    REX_CAPTURE_FAILED,
    REX_CAPTURE_CANCELLED
} rex_capture_state;

typedef enum {
    REX_PROCESS_RUNNING = 0,
    REX_PROCESS_EXITED,
    REX_PROCESS_WAIT_FAILED
} rex_process_state;

typedef enum {
    REX_SOURCE_ERROR_NONE = 0,
    REX_SOURCE_ERROR_READ,
    REX_SOURCE_ERROR_ENCODING,
    REX_SOURCE_ERROR_WAIT
} rex_source_error_stage;

typedef enum {
    REX_START_PENDING = 0,
    REX_START_OK,
    REX_START_FAILED
} rex_start_state;

/* A snapshot of source facts, never a second mutable output ledger. */
typedef struct {
    rex_u64 earliest_offset;
    rex_u64 next_offset;
    rex_capture_state capture;
    rex_process_state process;
    /* First source failure; later failures preserve this cause. The process
       and capture states still describe their separate completion facts. */
    rex_result result;
    rex_source_error_stage error_stage;
    unsigned long native_error;
    int exit_code;
    int exit_signal;
    /* Exec start is a separate fact from capture and process completion. */
    rex_start_state start;
    rex_result start_result;
    unsigned long start_native;
} rex_source_view;

/* The loop's sole ready queue. Each source embeds its own reusable node. */
struct rex_source_queue {
    rex_mutex *mutex;
    rex_source *head;
    rex_source *tail;
    unsigned sources;
};

rex_result rex_source_queue_init(rex_source_queue *queue, rex_error *err);
void rex_source_queue_free(rex_source_queue *queue);
/* Poll returns a borrowed source. Poll/handling and final owner release run
   on the event loop; workers retain the native process reference. All source
   refs must be released before the owning loop and its queue are closed. */
int rex_source_queue_poll(rex_source_queue *queue, rex_source **source, rex_u64 *token);

rex_result
rex_source_open(rex_source **out, rex_loop *loop, rex_u64 token, rex_size capacity, rex_error *err);
/* Session and native process each keep one lifetime reference. Releasing a
   native handle cannot invalidate retained output, and failed physical
   cleanup cannot leave a worker borrowing a freed session allocation. */
void rex_source_retain(rex_source *source);
void rex_source_release(rex_source *source);

/* One reader writes this ring. Capacity protects every byte at or above the
   highest submitted offset. Old submitted history may be overwritten.
   Writable waits up to timeout_ms for space (zero is nonblocking); AGAIN
   means full, CLOSED means capture ended. Write accepts an exact prefix,
   with zero bytes accepted on AGAIN. */
rex_result
rex_source_writable(rex_source *source, rex_size maximum, rex_size *capacity, rex_u32 timeout_ms);
rex_result rex_source_write(rex_source *source, const void *data, rex_size len, rex_size *written);
/* Data must be valid UTF-8. Write a complete prefix; if free ring space
   cannot fit the first character, wait for submitted output to make room. */
rex_result rex_source_write_text(
    rex_source *source,
    const void *data,
    rex_size len,
    rex_size *written,
    rex_u32 timeout_ms
);
rex_result rex_source_submit(rex_source *source, rex_u64 offset);
/* Copy output and its range/status under the same lock. A zero-sized read
   obtains only a snapshot. Reading does not grant write space. */
rex_size rex_source_read(
    rex_source *source,
    rex_u64 offset,
    void *out,
    rex_size capacity,
    rex_source_view *view
);

/* Reader completion and process exit are independent, immutable facts.
   Publishing them uses the same preallocated ready node as ordinary output;
   it cannot fail because an event allocation failed. */
void rex_source_finish(
    rex_source *source,
    rex_result result,
    rex_source_error_stage stage,
    unsigned long native_error
);
void rex_source_exited(
    rex_source *source,
    int code,
    int signal_number,
    rex_result wait_result,
    unsigned long native_error
);
/* Exec start is published once by the process owner. Later calls are ignored,
   and the fact remains distinct from capture EOF and process exit. */
void rex_source_started(rex_source *source);
void rex_source_start_failed(rex_source *source, rex_result result, unsigned long native_error);
/* Native cancellation ends capture and wakes its waiter, keeping output. */
void rex_source_cancel(rex_source *source);
/* Explicit abandonment also releases replay storage. The source record
   stays alive until its session and native process release their refs. */
void rex_source_discard(rex_source *source);

#if defined(REX_PORT_TEST)
void rex_source_test_fail_alloc(int stage);
#endif

#endif
