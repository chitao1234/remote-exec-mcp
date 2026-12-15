#include "rex/rex_random.h"
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_time_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct rex_loop {
    rex_source_queue sources;
};

struct rex_spawner {
    int unused;
};

struct rex_proc {
    int unused;
};

static rex_u64 fake_now_ms;
static int fake_now_frozen;
static int fake_stop_flag;

rex_result rex_loop_open(rex_loop **out, rex_error *err)
{
    rex_loop *loop;
    rex_result result;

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
    *out = loop;
    return REX_OK;
}

void rex_loop_close(rex_loop *loop)
{
    if (loop == NULL)
        return;
    rex_source_queue_free(&loop->sources);
    free(loop);
}

void rex_loop_set_reaper(rex_loop *loop, rex_loop_reaper_fn reaper, void *ctx)
{
    REX_UNUSED(loop);
    REX_UNUSED(reaper);
    REX_UNUSED(ctx);
}

rex_source_queue *rex_loop_sources(rex_loop *loop)
{
    return &loop->sources;
}

void rex_loop_wake(rex_loop *loop)
{
    REX_UNUSED(loop);
}

rex_result rex_loop_poll_event(rex_loop *loop, rex_event *event, rex_bool *has_event)
{
    if (has_event != NULL)
        *has_event = REX_FALSE;
    if (loop == NULL || event == NULL || has_event == NULL)
        return REX_ERR_INVALID;
    if (rex_source_queue_poll(&loop->sources, &event->source, &event->token))
        *has_event = REX_TRUE;
    return REX_OK;
}

rex_result
rex_loop_wait_event(rex_loop *loop, rex_event *event, rex_u32 timeout_ms, rex_bool *has_event)
{
    REX_UNUSED(timeout_ms);
    return rex_loop_poll_event(loop, event, has_event);
}

rex_result rex_spawner_open(rex_spawner **out, rex_error *err)
{
    rex_spawner *spawner;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid spawner output");
        return REX_ERR_INVALID;
    }
    spawner = (rex_spawner *)calloc(1U, sizeof(*spawner));
    if (spawner == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "spawner allocation failed");
        return REX_ERR_NOMEM;
    }
    *out = spawner;
    return REX_OK;
}

void rex_spawner_close(rex_spawner *spawner)
{
    free(spawner);
}

int rex_spawner_reap(void *ctx)
{
    REX_UNUSED(ctx);
    return 0;
}

rex_time rex_time_now(void)
{
    if (!fake_now_frozen)
        ++fake_now_ms;
    return rex_time_from_ms(fake_now_ms);
}

void rex_time_test_set(rex_time now)
{
    fake_now_ms = rex_time_ms(now);
    fake_now_frozen = 1;
}

void rex_time_test_advance(rex_duration span)
{
    fake_now_ms += rex_duration_value(span);
    fake_now_frozen = 1;
}

const char *rex_platform_name(void)
{
    return "fake";
}

rex_result rex_platform_self_path(char *path, rex_size capacity, rex_error *err)
{
    REX_UNUSED(path);
    REX_UNUSED(capacity);
    rex_error_set(err, REX_ERR_UNSUPPORTED, "self path is not available");
    return REX_ERR_UNSUPPORTED;
}

rex_result rex_stop_install(rex_error *err)
{
    REX_UNUSED(err);
    return REX_OK;
}

void rex_stop_reset(void)
{
    fake_stop_flag = 0;
}

void rex_stop_request(void)
{
    fake_stop_flag = 1;
}

int rex_stop_requested(void)
{
    return fake_stop_flag;
}

int rex_spawn_helper(int argc, char **argv)
{
    REX_UNUSED(argc);
    REX_UNUSED(argv);
    fprintf(stderr, "the spawn helper is only used on OS/2\n");
    return 1;
}

rex_result rex_spawn(
    rex_spawner *spawner,
    rex_block_pool *blocks,
    const rex_spawn_req *req,
    rex_u64 token,
    rex_proc **out,
    rex_error *err
)
{
    REX_UNUSED(spawner);
    REX_UNUSED(blocks);
    REX_UNUSED(req);
    REX_UNUSED(token);
    if (out != NULL)
        *out = NULL;
    rex_error_set(err, REX_ERR_UNSUPPORTED, "fake runtime cannot spawn");
    return REX_ERR_UNSUPPORTED;
}

void rex_proc_interrupt(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_kill(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_finish_output(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_release_retired(rex_proc *proc)
{
    REX_UNUSED(proc);
}

void rex_proc_release(rex_proc *proc)
{
    REX_UNUSED(proc);
}

static rex_u32 fake_random_state = 0x9e3779b9U;

rex_result rex_random_bytes(void *out, rex_size length, rex_error *err)
{
    rex_u8 *bytes = (rex_u8 *)out;

    if (length == 0U)
        return REX_OK;
    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "random output buffer is null");
        return REX_ERR_INVALID;
    }
    while (length != 0U) {
        fake_random_state ^= fake_random_state << 13U;
        fake_random_state ^= fake_random_state >> 17U;
        fake_random_state ^= fake_random_state << 5U;
        *bytes++ = (rex_u8)fake_random_state;
        --length;
    }
    return REX_OK;
}
