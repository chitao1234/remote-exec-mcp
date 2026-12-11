#include <stdlib.h>

#include "rex/rex_loop.h"
#include "rex/rex_runtime.h"
#include "rex/rex_spawn.h"
#include "native_os2_internal.h"

#if defined(REX_OS2_TEST)
static int test_fail_loop_event;

void rex_os2_test_fail_loop_event(int enabled)
{
    test_fail_loop_event = enabled;
}
#endif

struct rex_loop {
    rex_source_queue sources;
    HEV wake;
    rex_bool handles_valid;
    TID owner_tid;
    rex_loop_reaper_fn reaper;
    void *reaper_ctx;
};

rex_result rex_loop_open(rex_loop **out, rex_error *err)
{
    rex_loop *loop;
    rex_result result;
    APIRET rc;
    char loop_error_text[160];

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid loop output");
        return REX_ERR_INVALID;
    }
    loop = (rex_loop *)calloc(1U, sizeof(*loop));
    if (loop == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "loop allocation failed");
        return REX_ERR_NOMEM;
    }
    result = rex_source_queue_init(&loop->sources, err);
    if (result != REX_OK) {
        free(loop);
        return result;
    }
    rc = DosCreateEventSem(NULL, &loop->wake, 0UL, FALSE);
#if defined(REX_OS2_TEST)
    if (test_fail_loop_event)
        rc = ERROR_NOT_ENOUGH_MEMORY;
#endif
    if (rc != NO_ERROR) {
        rex_source_queue_free(&loop->sources);
        free(loop);
        rex_os2_format_error(
            loop_error_text,
            sizeof(loop_error_text),
            "cannot create OS/2 loop event (error ",
            (unsigned long)rc
        );
        rex_error_set(err, REX_ERR_IO, loop_error_text);
        return REX_ERR_IO;
    }
    loop->handles_valid = REX_TRUE;
    loop->owner_tid = rex_os2_current_tid();
    *out = loop;
    return REX_OK;
}

void rex_loop_close(rex_loop *loop)
{
    if (loop == NULL)
        return;
    rex_source_queue_free(&loop->sources);
    if (loop->handles_valid)
        rex_os2_close_event(loop->wake);
    free(loop);
}

void rex_loop_set_reaper(rex_loop *loop, rex_loop_reaper_fn reaper, void *ctx)
{
    if (loop == NULL)
        return;
    loop->reaper = reaper;
    loop->reaper_ctx = ctx;
}

rex_source_queue *rex_loop_sources(rex_loop *loop)
{
    return loop != NULL ? &loop->sources : NULL;
}

void rex_loop_wake(rex_loop *loop)
{
    if (loop != NULL && loop->handles_valid)
        rex_os2_post_event(loop->wake);
}

rex_result rex_loop_poll_event(rex_loop *loop, rex_event *event, rex_bool *has_event)
{
    if (has_event != NULL)
        *has_event = REX_FALSE;
    if (loop == NULL || event == NULL || has_event == NULL) {
        rex_log_fatal_error("loop", "invalid poll arguments");
        return REX_ERR_INVALID;
    }
    if (loop->owner_tid != 0 && rex_os2_current_tid() != loop->owner_tid) {
        rex_log_fatal_error("loop", "poll from non-owner thread");
        return REX_ERR_INVALID;
    }
    if (rex_source_queue_poll(&loop->sources, &event->source, &event->token)) {
        *has_event = REX_TRUE;
    }
    return REX_OK;
}

rex_result
rex_loop_wait_event(rex_loop *loop, rex_event *event, rex_u32 timeout_ms, rex_bool *has_event)
{
    APIRET rc;
    ULONG count;
    rex_result polled;
    rex_u32 remaining = timeout_ms;

    if (has_event != NULL)
        *has_event = REX_FALSE;
    if (loop == NULL || event == NULL || has_event == NULL) {
        rex_log_fatal_error("loop", "invalid wait arguments");
        return REX_ERR_INVALID;
    }
    for (;;) {
        rex_u32 slice;

        if (rex_stop_requested())
            return REX_ERR_INTERRUPTED;
        polled = rex_loop_poll_event(loop, event, has_event);
        if (polled != REX_OK || *has_event)
            return polled;
        if (remaining == 0U)
            return REX_OK;
        slice = remaining > REX_OS2_WAIT_SLICE ? REX_OS2_WAIT_SLICE : remaining;
        rc = DosWaitEventSem(loop->wake, (ULONG)slice);
        if (rc == NO_ERROR) {
            DosResetEventSem(loop->wake, &count);
            continue;
        }
        if (rc == ERROR_TIMEOUT) {
            if (remaining <= slice)
                return REX_OK;
            remaining -= slice;
            continue;
        }
        if (rc == ERROR_INTERRUPT) {
            if (rex_stop_requested())
                return REX_ERR_INTERRUPTED;
            continue;
        }
        rex_os2_log_failure(__FILE__, __LINE__, "DosWaitEventSem", rc, 0UL);
        return REX_ERR_IO;
    }
}
