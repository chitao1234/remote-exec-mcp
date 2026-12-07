#include "self_test_backend.h"

#include <string.h>

#include "rex/rex_platform.h"
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"

struct rex_loop {
    int live;
};

struct rex_spawner {
    int live;
};

struct rex_source {
    unsigned refs;
    int owner_live;
    rex_u64 submitted;
};

struct rex_proc {
    int live;
};

static struct {
    self_test_case test_case;
    self_test_backend_view view;
    rex_loop loop;
    rex_spawner spawner;
    rex_source source;
    rex_proc proc;
} backend;

static int require_contract(int condition)
{
    if (!condition)
        ++backend.view.contract_errors;
    return condition;
}

static const char *source_output(void)
{
    return backend.test_case == SELF_TEST_MISSING_MARKER ? "no marker\n" : "c89-self-test\n";
}

static void source_release_ref(void)
{
    if (--backend.source.refs == 0U)
        --backend.view.live_handles;
}

void self_test_backend_reset(self_test_case test_case)
{
    memset(&backend, 0, sizeof(backend));
    backend.test_case = test_case;
}

const self_test_backend_view *self_test_backend_inspect(void)
{
    return &backend.view;
}

rex_result rex_loop_open(rex_loop **out, rex_error *err)
{
    REX_UNUSED(err);
    if (!require_contract(out != NULL && !backend.loop.live))
        return REX_ERR_INVALID;
    backend.loop.live = 1;
    ++backend.view.live_handles;
    *out = &backend.loop;
    return REX_OK;
}

void rex_loop_close(rex_loop *loop)
{
    if (loop == NULL)
        return;
    if (!require_contract(
            loop == &backend.loop && backend.loop.live && backend.source.refs == 0U
            && !backend.proc.live
        ))
        return;
    backend.loop.live = 0;
    --backend.view.live_handles;
}

void rex_loop_set_reaper(rex_loop *loop, rex_loop_reaper_fn reaper, void *ctx)
{
    (void)require_contract(
        loop == &backend.loop && backend.loop.live && reaper == rex_spawner_reap
        && ctx == &backend.spawner && backend.spawner.live
    );
}

rex_result rex_spawner_open(rex_spawner **out, rex_error *err)
{
    REX_UNUSED(err);
    if (!require_contract(out != NULL && !backend.spawner.live))
        return REX_ERR_INVALID;
    backend.spawner.live = 1;
    ++backend.view.live_handles;
    *out = &backend.spawner;
    return REX_OK;
}

void rex_spawner_close(rex_spawner *spawner)
{
    if (spawner == NULL)
        return;
    if (!require_contract(
            spawner == &backend.spawner && backend.spawner.live && !backend.proc.live
        ))
        return;
    backend.spawner.live = 0;
    --backend.view.live_handles;
}

int rex_spawner_reap(void *ctx)
{
    (void)require_contract(ctx == &backend.spawner && backend.spawner.live);
    return 0;
}

rex_result
rex_source_open(rex_source **out, rex_loop *loop, rex_u64 token, rex_size capacity, rex_error *err)
{
    REX_UNUSED(token);
    ++backend.view.source_open_calls;
    if (!require_contract(
            out != NULL && loop == &backend.loop && backend.loop.live && backend.source.refs == 0U
            && capacity != 0U
        ))
        return REX_ERR_INVALID;
    *out = NULL;
    if (backend.test_case == SELF_TEST_SOURCE_OPEN_FAILURE) {
        rex_error_set(err, REX_ERR_IO, "injected self-test source failure");
        return REX_ERR_IO;
    }
    backend.source.refs = 1U;
    backend.source.owner_live = 1;
    ++backend.view.live_handles;
    *out = &backend.source;
    return REX_OK;
}

rex_size rex_source_read(
    rex_source *source,
    rex_u64 offset,
    void *out,
    rex_size capacity,
    rex_source_view *view
)
{
    const char *output = source_output();
    rex_size output_len = strlen(output);
    rex_size copied = 0U;

    if (!require_contract(view != NULL))
        return 0U;
    memset(view, 0, sizeof(*view));
    if (!require_contract(source == &backend.source && backend.source.owner_live)) {
        view->capture = REX_CAPTURE_FAILED;
        view->result = REX_ERR_INVALID;
        return 0U;
    }
    view->capture = REX_CAPTURE_EOF;
    view->process = REX_PROCESS_EXITED;
    switch (backend.test_case) {
    case SELF_TEST_SOURCE_FAILURE:
        view->capture = REX_CAPTURE_FAILED;
        view->process = REX_PROCESS_RUNNING;
        view->result = REX_ERR_IO;
        view->error_stage = REX_SOURCE_ERROR_READ;
        break;
    case SELF_TEST_MISSING_EOF:
        view->capture = REX_CAPTURE_OPEN;
        break;
    case SELF_TEST_MISSING_EXIT:
        view->process = REX_PROCESS_RUNNING;
        break;
    case SELF_TEST_WAIT_FAILURE:
        view->capture = REX_CAPTURE_OPEN;
        view->process = REX_PROCESS_RUNNING;
        break;
    case SELF_TEST_NONZERO_EXIT:
        view->exit_code = 7;
        break;
    default:
        break;
    }
    view->next_offset = output_len;
    if (offset < output_len && out != NULL && capacity != 0U) {
        rex_size remaining = output_len - (rex_size)offset;

        copied = remaining < capacity ? remaining : capacity;
        memcpy(out, output + (rex_size)offset, copied);
    }
    return copied;
}

rex_result rex_source_submit(rex_source *source, rex_u64 offset)
{
    if (!require_contract(
            source == &backend.source && backend.source.owner_live
            && offset >= backend.source.submitted && offset <= strlen(source_output())
        ))
        return REX_ERR_INVALID;
    backend.source.submitted = offset;
    return REX_OK;
}

void rex_source_release(rex_source *source)
{
    if (source == NULL)
        return;
    if (!require_contract(source == &backend.source && backend.source.owner_live))
        return;
    ++backend.view.source_release_calls;
    backend.source.owner_live = 0;
    source_release_ref();
}

rex_result rex_spawn(
    rex_spawner *spawner,
    rex_block_pool *blocks,
    const rex_spawn_req *request,
    rex_u64 token,
    rex_proc **out,
    rex_error *err
)
{
    const char *shell;

    REX_UNUSED(token);
    ++backend.view.spawn_calls;
    if (!require_contract(
            spawner == &backend.spawner && backend.spawner.live && blocks != NULL
            && blocks->memory != NULL && request != NULL && out != NULL && !backend.proc.live
        ))
        return REX_ERR_INVALID;
    shell = strcmp(rex_platform_name(), "os2") == 0 ? "cmd.exe" : "/bin/sh";
    backend.view.spawn_request_valid =
        request->command != NULL && strcmp(request->command, "echo c89-self-test") == 0
        && request->source == &backend.source && backend.source.owner_live && request->shell != NULL
        && strcmp(request->shell, shell) == 0;
    *out = NULL;
    if (backend.test_case == SELF_TEST_SPAWN_FAILURE) {
        rex_error_set(err, REX_ERR_IO, "injected self-test spawn failure");
        return REX_ERR_IO;
    }
    backend.proc.live = 1;
    ++backend.source.refs;
    ++backend.view.live_handles;
    *out = &backend.proc;
    return REX_OK;
}

void rex_proc_kill(rex_proc *proc)
{
    if (require_contract(proc == &backend.proc && backend.proc.live))
        ++backend.view.proc_kill_calls;
}

void rex_proc_release(rex_proc *proc)
{
    if (proc == NULL)
        return;
    if (!require_contract(proc == &backend.proc && backend.proc.live))
        return;
    ++backend.view.proc_release_calls;
    backend.proc.live = 0;
    source_release_ref();
    --backend.view.live_handles;
}

rex_result
rex_loop_wait_event(rex_loop *loop, rex_event *event, rex_u32 timeout_ms, rex_bool *has_event)
{
    if (!require_contract(
            loop == &backend.loop && backend.loop.live && event != NULL && has_event != NULL
        ))
        return REX_ERR_INVALID;
    memset(event, 0, sizeof(*event));
    *has_event = REX_FALSE;
    ++backend.view.wait_calls;
    if (backend.test_case == SELF_TEST_WAIT_FAILURE)
        return REX_ERR_IO;
    backend.view.elapsed_ms += timeout_ms;
    if (timeout_ms > backend.view.longest_wait_ms)
        backend.view.longest_wait_ms = timeout_ms;
    return REX_OK;
}

rex_time rex_time_now(void)
{
    return rex_time_from_ms(100U + backend.view.elapsed_ms);
}

const char *rex_platform_name(void)
{
    if (backend.test_case == SELF_TEST_FAKE_BACKEND)
        return "fake";
#if defined(REX_PLATFORM_OS2)
    return "os2";
#else
    return "posix";
#endif
}
