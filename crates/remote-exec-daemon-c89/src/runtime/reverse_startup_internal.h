#ifndef REX_REVERSE_STARTUP_INTERNAL_H
#define REX_REVERSE_STARTUP_INTERNAL_H

#include "reverse_internal.h"

typedef enum {
    STARTUP_STEP_PROGRESS = 0,
    STARTUP_STEP_WAIT_WRITABLE,
    STARTUP_STEP_WAIT_READABLE,
    STARTUP_STEP_WAIT_TIMER,
    STARTUP_STEP_READY,
    STARTUP_STEP_FAILED
} startup_step_action;

typedef struct {
    startup_step_action action;
    rex_u32 wait_ms;
} startup_step;

typedef struct {
    unsigned phase;
    rex_net *net;
    rex_buf registration;
    rex_size sent;
    rex_buf ack;
    rex_time deadline;
    rex_time retry_at;
    rex_u32 retry_ms;
    rex_u32 backoff_ms;
    rex_result last_result;
    rex_error last_error;
} reverse_startup;

void reverse_startup_init(reverse_startup *startup);
void reverse_startup_free(reverse_startup *startup);
/* Advances the connection attempt without waiting. A failed attempt is
   reported through STARTUP_STEP_FAILED and already scheduled its retry. */
rex_result reverse_startup_step(
    reverse_startup *startup,
    daemon_state *daemon,
    link_state *link,
    startup_step *step,
    rex_error *err
);
/* Schedules the next attempt after an established link is lost. */
void reverse_startup_schedule_retry(reverse_startup *startup);
rex_u32 reverse_startup_next_backoff(rex_u32 backoff);

#endif
