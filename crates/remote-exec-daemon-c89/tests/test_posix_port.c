#define _POSIX_C_SOURCE 200112L

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "rex/rex_runtime.h"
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
    test_capture_utf8_stream();
    CHECK(rex_test_port_shared_run() == 0);
    test_detached_stdin_release();
    if (failures != 0) {
        fprintf(stderr, "%d posix port test failure(s)\n", failures);
        return 1;
    }
    printf("posix port tests passed\n");
    return 0;
}
