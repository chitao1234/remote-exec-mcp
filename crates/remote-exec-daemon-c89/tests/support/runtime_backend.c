#include "runtime_backend.h"
#include "rex/rex_time_raw.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

struct rex_loop {
    rex_source_queue sources;
    rex_loop_reaper_fn reaper;
    void *reaper_ctx;
};
struct rex_spawner {
    int open;
};
struct rex_proc {
    struct rex_proc *next;
    rex_source *source;
    rex_buf input;
    int stdin_closed;
};

runtime_test_state runtime_test;
static rex_proc *processes;
static rex_time test_now;
static int test_stop;

void runtime_test_begin(void)
{
    assert(processes == NULL);
    memset(&runtime_test, 0, sizeof(runtime_test));
    test_now = rex_time_from_ms(1U);
    test_stop = 0;
}

void runtime_test_end(void)
{
    assert(runtime_test.process_count == 0U);
    assert(runtime_test.net_count == 0U);
    runtime_test_net_cleanup();
    while (processes != NULL) {
        rex_proc *next = processes->next;
        assert(processes->source == NULL);
        rex_buf_free(&processes->input);
        free(processes);
        processes = next;
    }
}

void runtime_test_set_time(rex_time now)
{
    test_now = now;
}
void runtime_test_advance(rex_duration span)
{
    test_now = rex_time_add(test_now, span);
}
rex_time rex_time_now(void)
{
    return test_now;
}

rex_result rex_loop_open(rex_loop **out, rex_error *err)
{
    rex_loop *loop;
    rex_result result;
    if (out == NULL)
        return REX_ERR_INVALID;
    *out = NULL;
    loop = (rex_loop *)calloc(1U, sizeof(*loop));
    if (loop == NULL)
        return REX_ERR_NOMEM;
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
    if (loop != NULL) {
        rex_source_queue_free(&loop->sources);
        free(loop);
    }
}
void rex_loop_set_reaper(rex_loop *loop, rex_loop_reaper_fn reaper, void *ctx)
{
    loop->reaper = reaper;
    loop->reaper_ctx = ctx;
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
    if (loop == NULL || event == NULL || has_event == NULL)
        return REX_ERR_INVALID;
    if (loop->reaper != NULL)
        loop->reaper(loop->reaper_ctx);
    *has_event = rex_source_queue_poll(&loop->sources, &event->source, &event->token);
    return REX_OK;
}
rex_result rex_loop_wait_event(rex_loop *loop, rex_event *event, rex_u32 ms, rex_bool *has_event)
{
    rex_result result = rex_loop_poll_event(loop, event, has_event);
    if (result == REX_OK && !*has_event)
        runtime_test_advance(rex_duration_ms(ms));
    return result;
}
rex_result rex_spawner_open(rex_spawner **out, rex_error *err)
{
    REX_UNUSED(err);
    *out = (rex_spawner *)calloc(1U, sizeof(**out));
    if (*out == NULL)
        return REX_ERR_NOMEM;
    (*out)->open = 1;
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
const char *rex_platform_name(void)
{
    return "runtime-test";
}
rex_result rex_platform_self_path(char *path, rex_size cap, rex_error *err)
{
    REX_UNUSED(path);
    REX_UNUSED(cap);
    rex_error_set(err, REX_ERR_UNSUPPORTED, "test backend has no executable path");
    return REX_ERR_UNSUPPORTED;
}
rex_result rex_stop_install(rex_error *err)
{
    REX_UNUSED(err);
    return REX_OK;
}
void rex_stop_reset(void)
{
    test_stop = 0;
}
void rex_stop_request(void)
{
    test_stop = 1;
}
int rex_stop_requested(void)
{
    return test_stop;
}
int rex_spawn_helper(int argc, char **argv)
{
    REX_UNUSED(argc);
    REX_UNUSED(argv);
    return 1;
}

rex_proc *runtime_test_proc(rex_source *source)
{
    rex_proc *proc = (rex_proc *)calloc(1U, sizeof(*proc));
    assert(proc != NULL && source != NULL);
    proc->source = source;
    proc->next = processes;
    processes = proc;
    rex_source_retain(source);
    ++runtime_test.process_count;
    return proc;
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
    REX_UNUSED(blocks);
    REX_UNUSED(token);
    assert(spawner != NULL && spawner->open && req != NULL && out != NULL);
    *out = NULL;
    if (runtime_test.spawn_result != REX_OK) {
        rex_error_set(err, runtime_test.spawn_result, "injected spawn failure");
        return runtime_test.spawn_result;
    }
    *out = runtime_test_proc(req->source);
    return REX_OK;
}
rex_result rex_stdin_submit(rex_proc *proc, const void *data, rex_size len, rex_error *err)
{
    assert(proc != NULL && proc->source != NULL);
    if (proc->stdin_closed) {
        rex_error_set(err, REX_ERR_CLOSED, "test process stdin is closed");
        return REX_ERR_CLOSED;
    }
    return rex_buf_append(&proc->input, data, len, err);
}
void rex_stdin_close(rex_proc *proc)
{
    assert(proc != NULL && proc->source != NULL);
    proc->stdin_closed = 1;
}
void rex_proc_interrupt(rex_proc *proc)
{
    assert(proc != NULL && proc->source != NULL);
    ++runtime_test.interrupts;
}
void rex_proc_kill(rex_proc *proc)
{
    assert(proc != NULL && proc->source != NULL);
    ++runtime_test.kills;
}
void rex_proc_finish_output(rex_proc *proc)
{
    assert(proc != NULL && proc->source != NULL);
    rex_source_finish(proc->source, REX_OK, REX_SOURCE_ERROR_NONE, 0U);
}
void rex_proc_release(rex_proc *proc)
{
    if (proc == NULL)
        return;
    assert(proc->source != NULL && runtime_test.process_count != 0U);
    rex_source_release(proc->source);
    proc->source = NULL;
    --runtime_test.process_count;
    /* The fixture retains only this released handle's test metadata, so a
       second release is diagnosed on OS/2 as well as sanitizer builds. */
}
void rex_proc_release_retired(rex_proc *proc)
{
    ++runtime_test.retired;
    rex_proc_release(proc);
}
