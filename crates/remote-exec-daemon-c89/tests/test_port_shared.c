/* Platform-neutral source and port lifecycle checks. */

#include <stdio.h>
#include <string.h>

#include "rex/rex_mutex.h"
#include "rex/rex_platform.h"
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"
#include "test_port_shared.h"

#if defined(REX_PLATFORM_OS2)
#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>
#include <process.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

static int failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

typedef void (*port_thread_fn)(void *argument);

typedef struct {
    port_thread_fn function;
    void *argument;
#if defined(REX_PLATFORM_OS2)
    TID id;
#else
    pthread_t id;
#endif
} port_thread;

typedef struct {
    rex_mutex *mutex;
    rex_condition *condition;
    unsigned arrivals;
    unsigned participants;
} port_gate;

static void port_thread_run(port_thread *thread)
{
    thread->function(thread->argument);
}

#if defined(REX_PLATFORM_OS2)
static void port_thread_entry(void *argument)
{
    port_thread_run((port_thread *)argument);
    _endthread();
}
#else
static void *port_thread_entry(void *argument)
{
    port_thread_run((port_thread *)argument);
    return NULL;
}
#endif

static int port_thread_start(port_thread *thread, port_thread_fn function, void *argument)
{
    thread->function = function;
    thread->argument = argument;
#if defined(REX_PLATFORM_OS2)
    thread->id = (TID)_beginthread(port_thread_entry, NULL, 64U * 1024U, thread);
    return thread->id != (TID)-1;
#else
    return pthread_create(&thread->id, NULL, port_thread_entry, thread) == 0;
#endif
}

static int port_thread_join(port_thread *thread)
{
#if defined(REX_PLATFORM_OS2)
    APIRET rc;

    do {
        rc = DosWaitThread(&thread->id, DCWW_WAIT);
    } while (rc == ERROR_INTERRUPT);
    return rc == NO_ERROR || rc == ERROR_INVALID_THREADID;
#else
    return pthread_join(thread->id, NULL) == 0;
#endif
}

static int port_gate_init(port_gate *gate, unsigned participants, rex_error *err)
{
    memset(gate, 0, sizeof(*gate));
    gate->participants = participants;
    if (rex_mutex_init(&gate->mutex, err) != REX_OK)
        return 0;
    if (rex_condition_init(&gate->condition, err) != REX_OK) {
        rex_mutex_destroy(gate->mutex);
        gate->mutex = NULL;
        return 0;
    }
    return 1;
}

static int port_gate_wait(port_gate *gate)
{
    rex_result result;
    rex_result unlock_result;

    result = rex_mutex_lock(gate->mutex);
    if (result != REX_OK)
        return 0;
    ++gate->arrivals;
    if (gate->arrivals == gate->participants) {
        result = rex_condition_signal(gate->condition);
    } else {
        while (gate->arrivals < gate->participants && result == REX_OK)
            result = rex_condition_wait(gate->condition, gate->mutex, 5000U);
    }
    unlock_result = rex_mutex_unlock(gate->mutex);
    return result == REX_OK && unlock_result == REX_OK && gate->arrivals == gate->participants;
}

static void port_gate_destroy(port_gate *gate)
{
    rex_condition_destroy(gate->condition);
    rex_mutex_destroy(gate->mutex);
}

static void test_capture_close_and_exit(void)
{
    rex_error error;
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_event event;
    rex_time deadline;
    unsigned char retained[16];
    rex_size expected_minimum = 8U;

    rex_error_clear(&error);
    CHECK(rex_block_pool_init(&pool, 4096U, 8U, &error) == REX_OK);
    if (pool.memory == NULL)
        return;
    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    CHECK(rex_spawner_open(&spawner, &error) == REX_OK);
    if (loop == NULL || spawner == NULL)
        goto done;
    rex_loop_set_reaper(loop, rex_spawner_reap, spawner);
    memset(&request, 0, sizeof(request));
#if defined(REX_PLATFORM_OS2)
    request.shell = "cmd.exe";
    request.command = "echo retained";
    request.workdir = ".";
    expected_minimum = 10U;
#else
    request.shell = "/bin/sh";
    request.command = "printf retained";
    request.workdir = "/tmp";
#endif
    CHECK(rex_source_open(&source, loop, 1U, 4096U, &error) == REX_OK);
    if (source == NULL)
        goto done;
    request.source = source;
    CHECK(rex_spawn(spawner, &pool, &request, 1U, &proc, &error) == REX_OK);
    if (proc == NULL)
        goto done;
    deadline = rex_time_add(rex_time_now(), rex_duration_ms(5000U));
    for (;;) {
        (void)rex_source_read(source, 0U, NULL, 0U, &view);
        if (view.capture != REX_CAPTURE_OPEN && view.process != REX_PROCESS_RUNNING)
            break;
        if (rex_time_reached(rex_time_now(), deadline))
            break;
        {
            rex_bool has_event = REX_FALSE;
            rex_result got = rex_loop_wait_event(loop, &event, 100U, &has_event);

            CHECK(got == REX_OK);
            if (has_event)
                CHECK(event.source == source && event.token == 1U);
        }
    }
    CHECK(view.capture == REX_CAPTURE_EOF);
    CHECK(view.process == REX_PROCESS_EXITED);
    CHECK(view.exit_code == 0 && view.exit_signal == 0);
    CHECK(view.next_offset >= expected_minimum);
    rex_proc_release_retired(proc);
    proc = NULL;
    CHECK(rex_source_read(source, 0U, retained, sizeof(retained), &view) >= 8U);
    CHECK(memcmp(retained, "retained", 8U) == 0);
    CHECK(view.capture == REX_CAPTURE_EOF && view.exit_code == 0);

done:
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(source);
    if (spawner != NULL)
        rex_spawner_close(spawner);
    rex_loop_close(loop);
    rex_block_pool_free(&pool);
}

static void test_detached_stdin_release(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_event event;
    rex_error error;
    rex_bool has_event = REX_FALSE;
    unsigned char chunk[4096];
    rex_u32 offset = 0U;
    rex_time deadline;
    rex_time start;

#if !defined(REX_PLATFORM_OS2)
    if (access("/usr/bin/setsid", X_OK) != 0 && access("/bin/setsid", X_OK) != 0) {
        printf("SKIP detached stdin release (setsid not found)\n");
        return;
    }
#endif
    rex_error_clear(&error);
    CHECK(rex_block_pool_init(&pool, 4096U, 8U, &error) == REX_OK);
    if (pool.memory == NULL)
        return;
    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    CHECK(rex_spawner_open(&spawner, &error) == REX_OK);
    if (loop == NULL || spawner == NULL)
        goto done;
    rex_loop_set_reaper(loop, rex_spawner_reap, spawner);
    CHECK(rex_source_open(&source, loop, 1U, 4096U, &error) == REX_OK);
    if (source == NULL)
        goto done;
    memset(&request, 0, sizeof(request));
#if defined(REX_PLATFORM_OS2)
    request.shell = "cmd.exe";
    request.command = "ping -n 5 127.0.0.1 >nul";
    request.workdir = ".";
#else
    request.shell = "/bin/sh";
    request.command = "setsid sh -c 'sleep 2'";
    request.workdir = "/tmp";
#endif
    request.source = source;
    CHECK(rex_spawn(spawner, &pool, &request, 1U, &proc, &error) == REX_OK);
    if (proc == NULL)
        goto done;

    deadline = rex_time_add(rex_time_now(), rex_duration_ms(5000U));
    do {
        (void)rex_source_read(source, 0U, NULL, 0U, &view);
        if (view.process == REX_PROCESS_RUNNING)
            break;
        has_event = REX_FALSE;
        (void)rex_loop_wait_event(loop, &event, 50U, &has_event);
    } while (rex_time_before(rex_time_now(), deadline));
    CHECK(view.process == REX_PROCESS_RUNNING);

    memset(chunk, 'x', sizeof(chunk));
    while (offset < 1048576U) {
        rex_u32 part = 1048576U - offset;

        if (part > sizeof(chunk))
            part = (rex_u32)sizeof(chunk);
        if (rex_stdin_submit(proc, chunk, part, &error) != REX_OK)
            break;
        offset += part;
    }
    CHECK(offset != 0U);
    start = rex_time_now();
    rex_proc_release(proc);
    proc = NULL;
    CHECK(rex_duration_value(rex_time_since(start, rex_time_now())) < 1000U);

done:
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(source);
    if (spawner != NULL)
        rex_spawner_close(spawner);
    rex_loop_close(loop);
    rex_block_pool_free(&pool);
}

static void test_source_writable_timeout_and_clamp(void)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_error error;
    rex_size written = 0U;
    rex_size available = 0U;
    rex_time start;

    rex_error_clear(&error);
    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    if (loop == NULL)
        return;
    CHECK(rex_source_open(&source, loop, 1U, 4U, &error) == REX_OK);
    if (source == NULL) {
        rex_loop_close(loop);
        return;
    }
    CHECK(rex_source_writable(source, 2U, &available, 0U) == REX_OK);
    CHECK(available == 2U);
    CHECK(rex_source_write(source, "full", 4U, &written) == REX_OK && written == 4U);
    start = rex_time_now();
    CHECK(rex_source_writable(source, 4U, &available, 50U) == REX_ERR_AGAIN);
    CHECK(available == 0U);
    CHECK(rex_duration_value(rex_time_since(start, rex_time_now())) < 1000U);
    written = 1U;
    start = rex_time_now();
    CHECK(rex_source_write_text(source, "x", 1U, &written, 50U) == REX_ERR_AGAIN);
    CHECK(written == 0U);
    CHECK(rex_duration_value(rex_time_since(start, rex_time_now())) < 1000U);
    rex_source_release(source);
    rex_loop_close(loop);
}

typedef struct {
    rex_loop *loop;
    rex_result result;
    rex_bool has_event;
} loop_owner_probe;

static void poll_from_non_owner(void *argument)
{
    loop_owner_probe *probe = (loop_owner_probe *)argument;
    rex_event event;

    probe->result = rex_loop_poll_event(probe->loop, &event, &probe->has_event);
}

static void test_loop_owner_guard(void)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_error error;
    rex_event event;
    rex_bool has_event = REX_FALSE;
    port_thread thread;
    loop_owner_probe probe;
    rex_size written = 0U;
    int started;

    rex_error_clear(&error);
    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    if (loop == NULL)
        return;
    CHECK(rex_source_open(&source, loop, 1U, 8U, &error) == REX_OK);
    if (source == NULL) {
        rex_loop_close(loop);
        return;
    }
    CHECK(rex_source_write(source, "x", 1U, &written) == REX_OK && written == 1U);
    probe.loop = loop;
    probe.result = REX_OK;
    probe.has_event = REX_FALSE;
    started = port_thread_start(&thread, poll_from_non_owner, &probe);
    CHECK(started);
    if (started) {
        CHECK(port_thread_join(&thread));
        CHECK(probe.result == REX_ERR_INVALID);
        CHECK(!probe.has_event);
    }
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && has_event);
    rex_source_release(source);
    rex_loop_close(loop);
}

typedef struct {
    rex_spawner *spawner;
    rex_block_pool *blocks;
    rex_spawn_req *request;
    rex_proc *proc;
    rex_result result;
    rex_error error;
} spawn_owner_probe;

static void spawn_from_non_owner(void *argument)
{
    spawn_owner_probe *probe = (spawn_owner_probe *)argument;

    rex_error_clear(&probe->error);
    probe->result =
        rex_spawn(probe->spawner, probe->blocks, probe->request, 1U, &probe->proc, &probe->error);
}

static void test_spawn_owner_guard(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_source *source = NULL;
    rex_spawn_req request;
    rex_error error;
    port_thread thread;
    spawn_owner_probe probe;
    int started;

    rex_error_clear(&error);
    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    if (loop == NULL)
        return;
    CHECK(rex_spawner_open(&spawner, &error) == REX_OK);
    if (spawner == NULL) {
        rex_loop_close(loop);
        return;
    }
    CHECK(rex_block_pool_init(&pool, 4096U, 8U, &error) == REX_OK);
    if (pool.memory == NULL) {
        rex_spawner_close(spawner);
        rex_loop_close(loop);
        return;
    }
    CHECK(rex_source_open(&source, loop, 1U, 8U, &error) == REX_OK);
    if (source == NULL) {
        rex_block_pool_free(&pool);
        rex_spawner_close(spawner);
        rex_loop_close(loop);
        return;
    }
    memset(&request, 0, sizeof(request));
#if defined(REX_PLATFORM_OS2)
    request.shell = "cmd.exe";
    request.command = "exit 0";
    request.workdir = ".";
#else
    request.shell = "/bin/sh";
    request.command = "true";
    request.workdir = "/tmp";
#endif
    request.source = source;
    memset(&probe, 0, sizeof(probe));
    probe.spawner = spawner;
    probe.blocks = &pool;
    probe.request = &request;
    started = port_thread_start(&thread, spawn_from_non_owner, &probe);
    CHECK(started);
    if (started) {
        CHECK(port_thread_join(&thread));
        CHECK(probe.result == REX_ERR_INVALID);
        CHECK(probe.proc == NULL);
        CHECK(strstr(probe.error.message, "owner") != NULL);
    }
    rex_source_release(source);
    rex_block_pool_free(&pool);
    rex_spawner_close(spawner);
    rex_loop_close(loop);
}

typedef struct {
    rex_source *source;
    port_gate gate;
} failure_notice_context;

static void post_source_failure(void *argument)
{
    failure_notice_context *context = (failure_notice_context *)argument;

    CHECK(port_gate_wait(&context->gate));
    rex_source_finish(context->source, REX_ERR_IO, REX_SOURCE_ERROR_READ, 42UL);
    rex_source_exited(context->source, 19, 0, REX_OK, 0UL);
}

static void test_source_failure_notice(void)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_error error;
    rex_event event;
    failure_notice_context context;
    port_thread thread;
    rex_size written;
    char prefix[16];
    int started;
    rex_bool has_event = REX_FALSE;
    rex_time deadline;

    rex_error_clear(&error);
    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    if (loop == NULL)
        return;
    CHECK(rex_source_open(&source, loop, 42U, sizeof(prefix), &error) == REX_OK);
    if (source == NULL) {
        rex_loop_close(loop);
        return;
    }
    CHECK(rex_source_write(source, "accepted-prefix", 15U, &written) == REX_OK);
    CHECK(written == 15U);
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && has_event);
    context.source = source;
    CHECK(port_gate_init(&context.gate, 2U, &error));
    if (context.gate.mutex == NULL || context.gate.condition == NULL) {
        rex_source_release(source);
        rex_loop_close(loop);
        return;
    }
    started = port_thread_start(&thread, post_source_failure, &context);
    CHECK(started);
    if (started) {
        CHECK(port_gate_wait(&context.gate));
        deadline = rex_time_add(rex_time_now(), rex_duration_ms(1000U));
        do {
            has_event = REX_FALSE;
            CHECK(rex_loop_wait_event(loop, &event, 20U, &has_event) == REX_OK);
        } while (!has_event && rex_time_before(rex_time_now(), deadline));
        CHECK(has_event);
        CHECK(event.source == source && event.token == 42U);
        CHECK(port_thread_join(&thread));
        CHECK(rex_source_read(source, 0U, prefix, sizeof(prefix), &view) == 15U);
        CHECK(memcmp(prefix, "accepted-prefix", 15U) == 0);
        CHECK(view.capture == REX_CAPTURE_FAILED && view.result == REX_ERR_IO);
        CHECK(view.error_stage == REX_SOURCE_ERROR_READ && view.native_error == 42UL);
        CHECK(view.process == REX_PROCESS_EXITED && view.exit_code == 19);
        rex_source_finish(source, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
        CHECK(rex_source_read(source, 0U, prefix, sizeof(prefix), &view) == 15U);
        CHECK(memcmp(prefix, "accepted-prefix", 15U) == 0);
        CHECK(view.capture == REX_CAPTURE_FAILED && view.exit_code == 19);
    }
    port_gate_destroy(&context.gate);
    rex_source_release(source);
    rex_loop_close(loop);
}

typedef struct {
    rex_source *source;
    rex_result result;
    rex_size written;
    port_gate gate;
} text_wait_context;

static void write_after_gate(void *argument)
{
    static const unsigned char euro[] = {0xE2U, 0x82U, 0xACU};
    text_wait_context *context = (text_wait_context *)argument;

    CHECK(port_gate_wait(&context->gate));
    context->result =
        rex_source_write_text(context->source, euro, sizeof(euro), &context->written, 5000U);
}

static void test_text_write_waits_for_character_space(void)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_error error;
    rex_size written;
    unsigned char output[8];
    text_wait_context context;
    port_thread thread;
    int started;

    rex_error_clear(&error);
    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    CHECK(rex_source_open(&source, loop, 1U, sizeof(output), &error) == REX_OK);
    if (source == NULL) {
        rex_loop_close(loop);
        return;
    }
    CHECK(rex_source_write(source, "1234567", 7U, &written) == REX_OK && written == 7U);
    memset(&context, 0, sizeof(context));
    context.source = source;
    CHECK(port_gate_init(&context.gate, 2U, &error));
    if (context.gate.mutex == NULL || context.gate.condition == NULL) {
        rex_source_release(source);
        rex_loop_close(loop);
        return;
    }
    started = port_thread_start(&thread, write_after_gate, &context);
    CHECK(started);
    if (started) {
        CHECK(port_gate_wait(&context.gate));
        CHECK(rex_source_submit(source, 1U) == REX_OK);
        CHECK(rex_source_submit(source, 2U) == REX_OK);
        CHECK(port_thread_join(&thread));
        CHECK(context.result == REX_OK && context.written == 3U);
        CHECK(rex_source_read(source, 2U, output, sizeof(output), &view) == sizeof(output));
        CHECK(memcmp(output, "34567\xe2\x82\xac", sizeof(output)) == 0);
        CHECK(view.earliest_offset == 2U && view.next_offset == 10U);
    }
    port_gate_destroy(&context.gate);
    rex_source_release(source);
    rex_loop_close(loop);
}

typedef struct {
    rex_source *source;
    rex_result result;
    rex_size available;
    port_gate gate;
} space_wait_context;

static void wait_for_capture_space(void *argument)
{
    space_wait_context *context = (space_wait_context *)argument;

    CHECK(port_gate_wait(&context->gate));
    context->result = rex_source_writable(context->source, 16U, &context->available, 5000U);
}

static void test_capture_space_wakeup(void)
{
    unsigned cancel;

    for (cancel = 0U; cancel < 2U; ++cancel) {
        rex_loop *loop = NULL;
        rex_source *source = NULL;
        rex_error error;
        rex_size written;
        rex_time start;
        space_wait_context context;
        port_thread thread;
        int started;

        rex_error_clear(&error);
        CHECK(rex_loop_open(&loop, &error) == REX_OK);
        CHECK(rex_source_open(&source, loop, 1U, 16U, &error) == REX_OK);
        if (source == NULL) {
            rex_loop_close(loop);
            return;
        }
        CHECK(rex_source_write(source, "0123456789abcdef", 16U, &written) == REX_OK);
        memset(&context, 0, sizeof(context));
        context.source = source;
        CHECK(port_gate_init(&context.gate, 2U, &error));
        if (context.gate.mutex == NULL || context.gate.condition == NULL) {
            rex_source_release(source);
            rex_loop_close(loop);
            return;
        }
        started = port_thread_start(&thread, wait_for_capture_space, &context);
        CHECK(started);
        if (started) {
            CHECK(port_gate_wait(&context.gate));
            start = rex_time_now();
            if (cancel)
                rex_source_cancel(source);
            else
                CHECK(rex_source_submit(source, 4U) == REX_OK);
            CHECK(port_thread_join(&thread));
            CHECK(rex_duration_value(rex_time_since(start, rex_time_now())) < 1000U);
            CHECK(context.result == (cancel ? REX_ERR_CLOSED : REX_OK));
            CHECK(context.available == (cancel ? 0U : 4U));
        }
        port_gate_destroy(&context.gate);
        rex_source_release(source);
        rex_loop_close(loop);
    }
}

int rex_test_port_shared_run(void)
{
    failures = 0;
    test_capture_close_and_exit();
    test_detached_stdin_release();
    test_source_writable_timeout_and_clamp();
    test_loop_owner_guard();
    test_spawn_owner_guard();
    test_source_failure_notice();
    test_text_write_waits_for_character_space();
    test_capture_space_wakeup();
    if (failures != 0)
        fprintf(stderr, "%d shared port test failure(s)\n", failures);
    return failures;
}
