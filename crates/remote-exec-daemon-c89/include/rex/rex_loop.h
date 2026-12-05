#ifndef REX_LOOP_H
#define REX_LOOP_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"
#include "rex/rex_source.h"
#include "rex/rex_time.h"

typedef struct rex_loop rex_loop;

typedef struct {
    rex_u64 token;
    rex_source *source;
} rex_event;

/* The reaper runs on the event-loop owner before polling sources. It returns
   true while children remain unreaped, so the loop can keep its wait short. */
typedef int (*rex_loop_reaper_fn)(void *ctx);

/* Poll, wait, and reaper calls must run on the loop owner thread. A call from
   another thread is a contract violation: it is logged and returns
   REX_ERR_INVALID. Success sets *has_event and returns REX_OK. */
rex_result rex_loop_open(rex_loop **out, rex_error *err);
void rex_loop_close(rex_loop *loop);
void rex_loop_set_reaper(rex_loop *loop, rex_loop_reaper_fn reaper, void *ctx);
rex_source_queue *rex_loop_sources(rex_loop *loop);
void rex_loop_wake(rex_loop *loop);
rex_result rex_loop_poll_event(rex_loop *loop, rex_event *event, rex_bool *has_event);
rex_result
rex_loop_wait_event(rex_loop *loop, rex_event *event, rex_u32 timeout_ms, rex_bool *has_event);

const char *rex_platform_name(void);
rex_result rex_platform_self_path(char *path, rex_size capacity, rex_error *err);
int rex_stop_requested(void);

#endif
