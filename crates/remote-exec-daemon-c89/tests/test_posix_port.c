#define _POSIX_C_SOURCE 200112L

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "rex/rex_runtime.h"
#include "rex/rex_posix_test.h"
#include "test_port_shared.h"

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
        rex_stop_reset();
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

static void stop_before_poll_hook(void)
{
    rex_stop_request();
}

static void test_stop_before_poll(void)
{
    rex_loop *loop = NULL;
    rex_event event;
    rex_bool has_event = REX_FALSE;
    rex_error err;
    rex_result result;

    rex_error_clear(&err);
    CHECK(rex_stop_install(&err) == REX_OK);
    rex_stop_reset();
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    if (loop == NULL)
        return;
    /* Request stop after the loop checks its flag but before poll blocks. */
    rex_posix_loop_test_before_poll(stop_before_poll_hook);
    memset(&event, 0, sizeof(event));
    result = rex_loop_wait_event(loop, &event, 5000U, &has_event);
    CHECK(result == REX_ERR_INTERRUPTED);
    CHECK(rex_stop_requested());
    rex_loop_close(loop);
    rex_stop_reset();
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
    CHECK(rex_spawn(spawner, &pool, &request, 1U, &proc, &err) == REX_OK);
    rex_spawn_test_delay_ms(0U);
    CHECK(proc != NULL);
    {
        rex_source_view view;
        rex_time deadline = rex_time_add(rex_time_now(), rex_duration_ms(2000U));

        for (;;) {
            rex_bool has_event = REX_FALSE;
            rex_event event;

            rex_source_read(source, 0U, NULL, 0U, &view);
            if (view.start != REX_START_PENDING)
                break;
            if (rex_time_reached(rex_time_now(), deadline))
                break;
            CHECK(rex_loop_wait_event(loop, &event, 10U, &has_event) == REX_OK);
        }
        CHECK(view.start == REX_START_FAILED);
        CHECK(view.start_result == REX_ERR_TIMEOUT);
    }
    rex_proc_release(proc);
    rex_source_release(source);
    close_runtime(loop, spawner);
    rex_block_pool_free(&pool);
}

static int
wait_for_spawn_exit(rex_loop *loop, rex_source *source, rex_u64 *cursor, rex_source_view *view)
{
    rex_time deadline = rex_time_add(rex_time_now(), rex_duration_ms(5000U));
    unsigned char output[128];

    for (;;) {
        rex_size copied = rex_source_read(source, *cursor, output, sizeof(output), view);
        rex_bool has_event = REX_FALSE;
        rex_event event;

        *cursor += copied;
        if (rex_source_submit(source, *cursor) != REX_OK)
            return 0;
        if (view->capture == REX_CAPTURE_EOF && view->process == REX_PROCESS_EXITED
            && *cursor == view->next_offset)
            return 1;
        if (view->capture == REX_CAPTURE_FAILED || view->process == REX_PROCESS_WAIT_FAILED
            || rex_time_reached(rex_time_now(), deadline))
            return 0;
        if (rex_loop_wait_event(loop, &event, 10U, &has_event) != REX_OK)
            return 0;
    }
}

static void run_spawn_failure_case(int api, unsigned occurrence, unsigned expected_pipe_fds)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_source *source = NULL;
    rex_source *success_source = NULL;
    rex_proc *proc = NULL;
    rex_spawn_req request;
    rex_source_view view;
    rex_error error;
    rex_result result;
    rex_u64 cursor = 0U;

    rex_error_clear(&error);
    CHECK(rex_block_pool_init(&pool, 256U, 4U, &error) == REX_OK);
    CHECK(open_runtime(&loop, &spawner, &error) == 1);
    if (loop == NULL || spawner == NULL)
        goto done;
    CHECK(rex_source_open(&source, loop, 1U, 256U, &error) == REX_OK);
    if (source == NULL)
        goto done;
    memset(&request, 0, sizeof(request));
    request.shell = "/bin/sh";
    request.command = "exit 0";
    request.workdir = "/tmp";
    request.spawn_timeout_ms = 2000U;
    request.source = source;

    if (api == REX_POSIX_SPAWN_FAIL_CLOEXEC || api == REX_POSIX_SPAWN_FAIL_NONBLOCKING) {
        rex_posix_spawn_test_fail(REX_POSIX_SPAWN_FAIL_NONE, 0U);
        rex_posix_native_test_fail(api == REX_POSIX_SPAWN_FAIL_CLOEXEC, occurrence);
    } else {
        rex_posix_spawn_test_fail(api, occurrence);
    }
    result = rex_spawn(spawner, &pool, &request, 1U, &proc, &error);
    CHECK(result == (api == REX_POSIX_SPAWN_FAIL_ALLOC ? REX_ERR_NOMEM : REX_ERR_IO));
    CHECK(proc == NULL);
    /* The spawner list cannot reap children whose setup never completed. */
    {
        int status;
        errno = 0;
        CHECK(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
    }
    CHECK(rex_posix_spawn_test_pipe_count() == expected_pipe_fds);
    CHECK(rex_posix_spawn_test_pipe_fds_closed());
    rex_source_release(source);
    source = NULL;

    /* Failure cleanup must leave the owner thread and spawner reusable. */
    CHECK(rex_source_open(&success_source, loop, 2U, 256U, &error) == REX_OK);
    if (success_source == NULL)
        goto done;
    request.command = "echo spawn-recovered";
    request.source = success_source;
    CHECK(rex_spawn(spawner, &pool, &request, 2U, &proc, &error) == REX_OK);
    CHECK(proc != NULL);
    if (proc != NULL) {
        rex_stdin_close(proc);
        CHECK(wait_for_spawn_exit(loop, success_source, &cursor, &view));
        CHECK(view.result == REX_OK && view.exit_code == 0);
        CHECK(view.capture == REX_CAPTURE_EOF && view.process == REX_PROCESS_EXITED);
        rex_proc_release(proc);
        proc = NULL;
    }

done:
    rex_posix_spawn_test_fail(REX_POSIX_SPAWN_FAIL_NONE, 0U);
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(success_source);
    rex_source_release(source);
    close_runtime(loop, spawner);
    rex_block_pool_free(&pool);
}

static void test_spawn_failure_cleanup(void)
{
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_PIPE, 1U, 0U);
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_PIPE, 2U, 2U);
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_PIPE, 3U, 4U);
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_FORK, 1U, 6U);
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_PTHREAD_CREATE, 1U, 6U);
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_PTHREAD_CREATE, 2U, 6U);
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_ALLOC, 1U, 6U);
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_MUTEX, 1U, 6U);
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_CONDITION, 1U, 6U);
    run_spawn_failure_case(REX_POSIX_SPAWN_FAIL_CLOEXEC, 1U, 6U); /* close-on-exec before fork */
    run_spawn_failure_case(
        REX_POSIX_SPAWN_FAIL_NONBLOCKING,
        1U,
        6U
    ); /* nonblocking stdin after fork */
}

static void test_loop_setup_failure(void)
{
    rex_loop *loop = (rex_loop *)1;
    rex_error error;

    rex_posix_native_test_fail(0, 1U);
    CHECK(rex_loop_open(&loop, &error) == REX_ERR_IO);
    CHECK(loop == NULL && strstr(error.message, "O_NONBLOCK") != NULL);
    rex_posix_native_test_fail(1, 1U);
    CHECK(rex_loop_open(&loop, &error) == REX_ERR_IO);
    CHECK(loop == NULL && strstr(error.message, "FD_CLOEXEC") != NULL);
    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    rex_loop_close(loop);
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
    rex_stop_reset();
    CHECK(rex_stop_install(&err) == REX_OK);
    memset(&action, 0, sizeof(action));
    CHECK(sigaction(SIGINT, NULL, &action) == 0);
    CHECK(action.sa_handler != SIG_DFL && action.sa_handler != SIG_IGN);
    memset(&action, 0, sizeof(action));
    CHECK(sigaction(SIGCHLD, NULL, &action) == 0);
    CHECK(action.sa_handler != SIG_DFL && action.sa_handler != SIG_IGN);
    memset(&action, 0, sizeof(action));
    CHECK(sigaction(SIGPIPE, NULL, &action) == 0);
    CHECK(action.sa_handler == SIG_IGN);
    rex_stop_request();
    CHECK(rex_stop_install(&err) == REX_OK);
    CHECK(rex_stop_requested());
    /* Opening a loop must not touch process signal state or stop state. */
    action.sa_handler = SIG_DFL;
    CHECK(sigaction(SIGPIPE, &action, NULL) == 0);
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
    test_stop_before_poll();
    test_spawn_timeout();
    test_spawn_failure_cleanup();
    test_loop_setup_failure();
    test_capture_utf8_stream();
    CHECK(rex_test_port_shared_run() == 0);
    if (failures != 0) {
        fprintf(stderr, "%d posix port test failure(s)\n", failures);
        return 1;
    }
    printf("posix port tests passed\n");
    return 0;
}
