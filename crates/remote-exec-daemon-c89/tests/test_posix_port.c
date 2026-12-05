#define _POSIX_C_SOURCE 200112L

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "rex/rex_runtime.h"

static int failures;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures; \
        } \
    } while (0)

static int open_runtime(rex_loop **loop, rex_spawner **spawner, rex_error *err)
{
    *loop = NULL;
    *spawner = NULL;
    if (rex_loop_open(loop, err) != REX_OK)
        return 0;
    if (rex_spawner_open(spawner, err) != REX_OK) {
        rex_loop_close(*loop);
        *loop = NULL;
        return 0;
    }
    rex_loop_set_reaper(*loop, rex_spawner_reap, *spawner);
    return 1;
}

static void close_runtime(rex_loop *loop, rex_spawner *spawner)
{
    if (spawner != NULL)
        rex_spawner_close(spawner);
    if (loop != NULL)
        rex_loop_close(loop);
}

typedef struct {
    rex_source *source;
    pthread_barrier_t barrier;
} post_context;

static void *poster(void *argument)
{
    post_context *context = (post_context *)argument;

    pthread_barrier_wait(&context->barrier);
    rex_source_finish(context->source, REX_ERR_IO, REX_SOURCE_ERROR_READ, 42UL);
    rex_source_exited(context->source, 19, 0, REX_OK, 0UL);
    return NULL;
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
    char retained[16];

    rex_error_clear(&error);
    CHECK(rex_block_pool_init(&pool, 4096U, 8U, &error) == REX_OK);
    if (pool.memory == NULL)
        return;
    CHECK(open_runtime(&loop, &spawner, &error) == 1);
    if (loop == NULL) {
        rex_block_pool_free(&pool);
        return;
    }
    memset(&request, 0, sizeof(request));
    request.shell = "/bin/sh";
    request.command = "printf retained; exit 17";
    request.workdir = "/tmp";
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
    CHECK(view.exit_code == 17 && view.exit_signal == 0);
    CHECK(view.next_offset == 8U);
    rex_proc_release_retired(proc);
    proc = NULL;
    /* Native handle release must leave the caller's terminal snapshot alive. */
    CHECK(rex_source_read(source, 0U, retained, sizeof(retained), &view) == 8U);
    CHECK(memcmp(retained, "retained", 8U) == 0);
    CHECK(view.capture == REX_CAPTURE_EOF && view.exit_code == 17);

done:
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(source);
    close_runtime(loop, spawner);
    rex_block_pool_free(&pool);
}

static void test_capture_utf8_stream(void)
{
    static const unsigned char input[] = "plain\0\xc2\xa2\xe2\x82\xac\xf0\x9f\x98\x80"
                                         "\xff\xfe\xc0\xaf\xed\xa0\x80\xf4\x90\x80\x80"
                                         "\xe2\x82";
    static const unsigned char expected[] = "plain\0\xc2\xa2\xe2\x82\xac\xf0\x9f\x98\x80"
                                            "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"
                                            "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"
                                            "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"
                                            "\xef\xbf\xbd";
    static const rex_size block_sizes[] = {1U, 2U, 3U, 4U, 4096U};
    unsigned index;

    for (index = 0U; index < sizeof(block_sizes) / sizeof(block_sizes[0]); ++index) {
        rex_loop *loop = NULL;
        rex_spawner *spawner = NULL;
        rex_block_pool pool;
        rex_source *source = NULL;
        rex_proc *proc = NULL;
        rex_spawn_req request;
        rex_source_view view;
        rex_error error;
        rex_event event;
        unsigned char output[sizeof(expected)];
        rex_size captured = 0U;
        rex_time deadline;

        CHECK(rex_block_pool_init(&pool, block_sizes[index], 2U, &error) == REX_OK);
        CHECK(open_runtime(&loop, &spawner, &error) == 1);
        if (loop == NULL) {
            rex_block_pool_free(&pool);
            continue;
        }
        CHECK(rex_source_open(&source, loop, 1U, 4U, &error) == REX_OK);
        if (source == NULL)
            goto done;
        memset(&request, 0, sizeof(request));
        request.shell = "/bin/sh";
        request.command = "cat";
        request.workdir = "/tmp";
        request.source = source;
        CHECK(rex_spawn(spawner, &pool, &request, 1U, &proc, &error) == REX_OK);
        if (proc == NULL)
            goto done;
        CHECK(rex_stdin_submit(proc, input, sizeof(input) - 1U, &error) == REX_OK);
        rex_stdin_close(proc);
        deadline = rex_time_add(rex_time_now(), rex_duration_ms(5000U));
        for (;;) {
            rex_size count = rex_source_read(
                source,
                captured,
                output + captured,
                sizeof(output) - captured,
                &view
            );

            captured += count;
            CHECK(rex_source_submit(source, captured) == REX_OK);
            if (view.capture != REX_CAPTURE_OPEN && view.process != REX_PROCESS_RUNNING
                && captured == view.next_offset)
                break;
            if (captured == sizeof(output) || rex_time_reached(rex_time_now(), deadline))
                break;
            {
                rex_bool has_event = REX_FALSE;

                if (rex_loop_wait_event(loop, &event, 10U, &has_event) != REX_OK)
                    break;
            }
        }
        CHECK(view.capture == REX_CAPTURE_EOF && view.process == REX_PROCESS_EXITED);
        CHECK(view.result == REX_OK && view.exit_code == 0);
        CHECK(captured == sizeof(expected) - 1U && view.next_offset == captured);
        if (captured == sizeof(expected) - 1U)
            CHECK(memcmp(output, expected, captured) == 0);
    done:
        if (proc != NULL)
            rex_proc_release(proc);
        rex_source_release(source);
        close_runtime(loop, spawner);
        rex_block_pool_free(&pool);
    }
}

static void test_source_failure_notice(void)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_error error;
    rex_event event;
    post_context context;
    pthread_t thread;
    rex_size written;
    char prefix[16];
    int started;
    int barrier_ready;
    rex_bool got = REX_FALSE;
    rex_time deadline;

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
    {
        rex_bool has_event = REX_FALSE;

        CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && has_event);
    }
    context.source = source;
    barrier_ready = pthread_barrier_init(&context.barrier, NULL, 2) == 0;
    CHECK(barrier_ready);
    if (!barrier_ready) {
        rex_source_release(source);
        rex_loop_close(loop);
        return;
    }
    started = pthread_create(&thread, NULL, poster, &context) == 0;
    CHECK(started);
    if (started) {
        /* An earlier polled notice can leave a wake byte behind. A wake
           without ready work is allowed; the new completion must still
           become observable within the deadline. */
        pthread_barrier_wait(&context.barrier);
        deadline = rex_time_add(rex_time_now(), rex_duration_ms(1000U));
        while (!got && rex_time_before(rex_time_now(), deadline)) {
            rex_bool has_event = REX_FALSE;
            rex_result wait_result = rex_loop_wait_event(loop, &event, 20U, &has_event);

            CHECK(wait_result == REX_OK);
            if (wait_result != REX_OK)
                break;
            got = has_event;
        }
        CHECK(got);
        CHECK(event.source == source && event.token == 42U);
        CHECK(pthread_join(thread, NULL) == 0);
        CHECK(pthread_barrier_destroy(&context.barrier) == 0);
        CHECK(rex_source_read(source, 0U, prefix, sizeof(prefix), &view) == 15U);
        CHECK(memcmp(prefix, "accepted-prefix", 15U) == 0);
        CHECK(view.capture == REX_CAPTURE_FAILED && view.result == REX_ERR_IO);
        CHECK(view.error_stage == REX_SOURCE_ERROR_READ && view.native_error == 42UL);
        CHECK(view.process == REX_PROCESS_EXITED && view.exit_code == 19);
        rex_source_finish(source, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
        CHECK(rex_source_read(source, 0U, prefix, sizeof(prefix), &view) == 15U);
        CHECK(memcmp(prefix, "accepted-prefix", 15U) == 0);
        CHECK(view.capture == REX_CAPTURE_FAILED && view.exit_code == 19);
    } else {
        CHECK(pthread_barrier_destroy(&context.barrier) == 0);
    }
    rex_source_release(source);
    rex_loop_close(loop);
}

typedef struct {
    rex_source *source;
    rex_result result;
    rex_size available;
    pthread_barrier_t barrier;
} space_wait;

typedef struct {
    rex_source *source;
    rex_result result;
    rex_size written;
    pthread_barrier_t barrier;
} text_wait;

static void *wait_for_space(void *argument)
{
    space_wait *wait = (space_wait *)argument;

    pthread_barrier_wait(&wait->barrier);
    wait->result = rex_source_writable(wait->source, 16U, &wait->available, 5000U);
    return NULL;
}

static void *wait_for_text_space(void *argument)
{
    static const unsigned char euro[] = {0xE2U, 0x82U, 0xACU};
    text_wait *wait = (text_wait *)argument;

    pthread_barrier_wait(&wait->barrier);
    wait->result = rex_source_write_text(wait->source, euro, sizeof(euro), &wait->written, 5000U);
    return NULL;
}

static void test_text_write_waits_for_character_space(void)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_error error;
    rex_size written;
    unsigned char output[8];
    text_wait wait;
    pthread_t thread;
    int started;
    int barrier_ready;

    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    CHECK(rex_source_open(&source, loop, 1U, sizeof(output), &error) == REX_OK);
    if (source == NULL) {
        rex_loop_close(loop);
        return;
    }
    CHECK(rex_source_write(source, "1234567", 7U, &written) == REX_OK && written == 7U);
    memset(&wait, 0, sizeof(wait));
    wait.source = source;
    barrier_ready = pthread_barrier_init(&wait.barrier, NULL, 2) == 0;
    CHECK(barrier_ready);
    if (!barrier_ready) {
        rex_source_release(source);
        rex_loop_close(loop);
        return;
    }
    started = pthread_create(&thread, NULL, wait_for_text_space, &wait) == 0;
    CHECK(started);
    if (started) {
        pthread_barrier_wait(&wait.barrier);
        CHECK(rex_source_submit(source, 1U) == REX_OK);
        CHECK(rex_source_submit(source, 2U) == REX_OK);
        CHECK(pthread_join(thread, NULL) == 0);
        CHECK(pthread_barrier_destroy(&wait.barrier) == 0);
        CHECK(wait.result == REX_OK && wait.written == 3U);
        CHECK(rex_source_read(source, 2U, output, sizeof(output), &view) == sizeof(output));
        CHECK(memcmp(output, "34567\xe2\x82\xac", sizeof(output)) == 0);
        CHECK(view.earliest_offset == 2U && view.next_offset == 10U);
    } else {
        CHECK(pthread_barrier_destroy(&wait.barrier) == 0);
    }
    rex_source_release(source);
    rex_loop_close(loop);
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
        space_wait wait;
        pthread_t thread;
        int started;
        int barrier_ready;

        CHECK(rex_loop_open(&loop, &error) == REX_OK);
        CHECK(rex_source_open(&source, loop, 1U, 16U, &error) == REX_OK);
        if (source == NULL) {
            rex_loop_close(loop);
            return;
        }
        CHECK(rex_source_write(source, "0123456789abcdef", 16U, &written) == REX_OK);
        memset(&wait, 0, sizeof(wait));
        wait.source = source;
        barrier_ready = pthread_barrier_init(&wait.barrier, NULL, 2) == 0;
        CHECK(barrier_ready);
        if (!barrier_ready) {
            rex_source_release(source);
            rex_loop_close(loop);
            return;
        }
        started = pthread_create(&thread, NULL, wait_for_space, &wait) == 0;
        CHECK(started);
        if (started) {
            pthread_barrier_wait(&wait.barrier);
            start = rex_time_now();
            if (cancel)
                rex_source_cancel(source);
            else
                CHECK(rex_source_submit(source, 4U) == REX_OK);
            CHECK(pthread_join(thread, NULL) == 0);
            CHECK(pthread_barrier_destroy(&wait.barrier) == 0);
            CHECK(rex_duration_value(rex_time_since(start, rex_time_now())) < 1000U);
            CHECK(wait.result == (cancel ? REX_ERR_CLOSED : REX_OK));
            CHECK(wait.available == (cancel ? 0U : 4U));
        } else {
            CHECK(pthread_barrier_destroy(&wait.barrier) == 0);
        }
        rex_source_release(source);
        rex_loop_close(loop);
    }
}

static void test_detached_stdin_release(void)
{
    rex_error error;
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    static unsigned char chunk[4096];
    rex_u32 offset;
    rex_time start;
    rex_u64 elapsed;

    if (access("/usr/bin/setsid", X_OK) != 0 && access("/bin/setsid", X_OK) != 0) {
        printf("SKIP detached stdin release (setsid not found)\n");
        return;
    }
    rex_error_clear(&error);
    CHECK(rex_block_pool_init(&pool, 4096U, 8U, &error) == REX_OK);
    if (pool.memory == NULL)
        return;
    CHECK(open_runtime(&loop, &spawner, &error) == 1);
    if (loop == NULL) {
        rex_block_pool_free(&pool);
        return;
    }
    memset(&request, 0, sizeof(request));
    request.shell = "/bin/sh";
    request.command = "setsid sh -c 'sleep 2'";
    request.workdir = "/tmp";
    CHECK(rex_source_open(&source, loop, 1U, 4096U, &error) == REX_OK);
    request.source = source;
    if (source != NULL)
        CHECK(rex_spawn(spawner, &pool, &request, 1U, &proc, &error) == REX_OK);
    if (source == NULL || proc == NULL) {
        rex_source_release(source);
        close_runtime(loop, spawner);
        rex_block_pool_free(&pool);
        return;
    }
    memset(chunk, 'x', sizeof(chunk));
    offset = 0U;
    while (offset < 1048576U) {
        rex_u32 part = 1048576U - offset;
        if (part > sizeof(chunk))
            part = (rex_u32)sizeof(chunk);
        if (rex_stdin_submit(proc, chunk, part, &error) != REX_OK)
            break;
        offset += part;
    }
    start = rex_time_now();
    rex_proc_release(proc);
    elapsed = rex_duration_value(rex_time_since(start, rex_time_now()));
    CHECK(elapsed < 1000U);
    rex_source_release(source);
    close_runtime(loop, spawner);
    rex_block_pool_free(&pool);
}

typedef struct {
    rex_loop *loop;
    rex_result result;
    rex_bool has_event;
} poll_probe;

static void *poll_probe_worker(void *argument)
{
    poll_probe *probe = (poll_probe *)argument;
    rex_event event;

    probe->result = rex_loop_poll_event(probe->loop, &event, &probe->has_event);
    return NULL;
}

typedef struct {
    rex_spawner *spawner;
    rex_block_pool *blocks;
    rex_spawn_req *request;
    rex_proc *proc;
    rex_result result;
    rex_error error;
} spawn_probe;

static void *spawn_probe_worker(void *argument)
{
    spawn_probe *probe = (spawn_probe *)argument;

    rex_error_clear(&probe->error);
    probe->result =
        rex_spawn(probe->spawner, probe->blocks, probe->request, 1U, &probe->proc, &probe->error);
    return NULL;
}

static void test_loop_owner_guard(void)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_error error;
    rex_event event;
    rex_bool has_event;
    pthread_t thread;
    poll_probe probe;
    rex_size written = 0U;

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
    CHECK(pthread_create(&thread, NULL, poll_probe_worker, &probe) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(probe.result == REX_ERR_INVALID);
    CHECK(!probe.has_event);
    /* The non-owner call must not consume the queued event. */
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && has_event);
    rex_source_release(source);
    rex_loop_close(loop);
}

static void test_spawn_owner_guard(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_source *source = NULL;
    rex_spawn_req request;
    rex_error error;
    pthread_t thread;
    spawn_probe probe;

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
    request.shell = "/bin/sh";
    request.command = "true";
    request.workdir = "/tmp";
    request.source = source;
    memset(&probe, 0, sizeof(probe));
    probe.spawner = spawner;
    probe.blocks = &pool;
    probe.request = &request;
    CHECK(pthread_create(&thread, NULL, spawn_probe_worker, &probe) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(probe.result == REX_ERR_INVALID);
    CHECK(probe.proc == NULL);
    CHECK(strstr(probe.error.message, "owner") != NULL);
    rex_source_release(source);
    rex_block_pool_free(&pool);
    rex_spawner_close(spawner);
    rex_loop_close(loop);
}

static void test_stop_interrupts_wait(int signal_number)
{
    int ready[2];
    pid_t pid;
    char byte = 'x';
    int status = 0;

    CHECK(pipe(ready) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        rex_loop *loop = NULL;
        rex_event event;
        rex_bool has_event = REX_FALSE;
        rex_error err;
        rex_result result;

        close(ready[0]);
        rex_error_clear(&err);
        if (rex_stop_install(&err) != REX_OK)
            _exit(10);
        if (rex_loop_open(&loop, &err) != REX_OK)
            _exit(11);
        if (write(ready[1], &byte, 1) != 1)
            _exit(12);
        memset(&event, 0, sizeof(event));
        result = rex_loop_wait_event(loop, &event, 5000U, &has_event);
        rex_loop_close(loop);
        if (result != REX_ERR_INTERRUPTED)
            _exit(13);
        if (!rex_stop_requested())
            _exit(14);
        _exit(0);
    }
    close(ready[1]);
    CHECK(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    CHECK(kill(pid, signal_number) == 0);
    CHECK(kill(pid, signal_number) == 0);
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_spawn_timeout(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_source *source = NULL;
    rex_proc *proc = NULL;
    rex_spawn_req request;
    rex_error err;

    rex_error_clear(&err);
    CHECK(rex_block_pool_init(&pool, 64U, 2U, &err) == REX_OK);
    CHECK(open_runtime(&loop, &spawner, &err) == 1);
    CHECK(rex_source_open(&source, loop, 1U, 64U, &err) == REX_OK);
    if (source == NULL) {
        close_runtime(loop, spawner);
        rex_block_pool_free(&pool);
        return;
    }
    memset(&request, 0, sizeof(request));
    request.shell = "/bin/sh";
    request.command = "echo delayed";
    request.workdir = "/tmp";
    request.spawn_timeout_ms = 50U;
    request.source = source;
    rex_spawn_test_delay_ms(500U);
    CHECK(rex_spawn(spawner, &pool, &request, 1U, &proc, &err) == REX_ERR_TIMEOUT);
    rex_spawn_test_delay_ms(0U);
    CHECK(proc == NULL);
    rex_source_release(source);
    close_runtime(loop, spawner);
    rex_block_pool_free(&pool);
}

int main(void)
{
    rex_loop *loop = NULL;
    rex_error err;
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGPIPE, &action, NULL) == 0);
    CHECK(rex_stop_install(&err) == REX_OK);
    memset(&action, 0, sizeof(action));
    CHECK(sigaction(SIGINT, NULL, &action) == 0);
    CHECK(action.sa_handler != SIG_DFL && action.sa_handler != SIG_IGN);
    memset(&action, 0, sizeof(action));
    CHECK(sigaction(SIGCHLD, NULL, &action) == 0);
    CHECK(action.sa_handler == SIG_DFL);
    memset(&action, 0, sizeof(action));
    CHECK(sigaction(SIGPIPE, NULL, &action) == 0);
    CHECK(action.sa_handler == SIG_IGN);
    /* Opening a loop must not touch process signal state or stop state. */
    action.sa_handler = SIG_DFL;
    CHECK(sigaction(SIGPIPE, &action, NULL) == 0);
    rex_stop_request();
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    CHECK(rex_stop_requested());
    memset(&action, 0, sizeof(action));
    CHECK(sigaction(SIGPIPE, NULL, &action) == 0);
    CHECK(action.sa_handler == SIG_DFL);
    rex_loop_close(loop);
    rex_stop_reset();
    /* Restore the process-wide SIGPIPE policy for the remaining tests. */
    CHECK(rex_stop_install(&err) == REX_OK);
    test_stop_interrupts_wait(SIGTERM);
    test_stop_interrupts_wait(SIGINT);
    test_spawn_timeout();
    test_capture_close_and_exit();
    test_capture_utf8_stream();
    test_source_failure_notice();
    test_text_write_waits_for_character_space();
    test_capture_space_wakeup();
    test_detached_stdin_release();
    test_loop_owner_guard();
    test_spawn_owner_guard();
    if (failures != 0) {
        fprintf(stderr, "%d posix port test failure(s)\n", failures);
        return 1;
    }
    printf("posix port tests passed\n");
    return 0;
}
