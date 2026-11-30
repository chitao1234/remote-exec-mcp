#define _POSIX_C_SOURCE 200112L

#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "rex/rex_port.h"

static int failures;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

typedef struct {
    rex_source *source;
} post_context;

static void *poster(void *argument)
{
    post_context *context = (post_context *)argument;

    poll(NULL, 0, 10);
    rex_source_finish(context->source, REX_ERR_IO, REX_SOURCE_ERROR_READ, 42UL);
    rex_source_exited(context->source, 19, 0, REX_OK, 0UL);
    return NULL;
}

static void test_capture_close_and_exit(void)
{
    rex_error error;
    rex_port *port = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_event event;
    rex_u64 deadline;
    char retained[16];

    rex_error_clear(&error);
    if (rex_block_pool_init(&pool, 4096U, 8U, &error) != REX_OK) {
        CHECK(0);
        return;
    }
    if (rex_port_open(&port, &error) != REX_OK) {
        CHECK(0);
        rex_block_pool_free(&pool);
        return;
    }
    rex_port_set_block_pool(port, &pool);
    memset(&request, 0, sizeof(request));
    request.shell = "/bin/sh";
    request.command = "printf retained; exit 17";
    request.workdir = "/tmp";
    if (rex_source_open(&source, port, 1U, 4096U, &error) != REX_OK) {
        CHECK(0);
        goto done;
    }
    request.source = source;
    if (rex_spawn(port, &request, 1U, &proc, &error) != REX_OK) {
        CHECK(0);
        goto done;
    }
    deadline = rex_port_now_ms(port) + 5000U;
    for (;;) {
        (void)rex_source_read(source, 0U, NULL, 0U, &view);
        if (view.capture != REX_CAPTURE_OPEN && view.process != REX_PROCESS_RUNNING)
            break;
        if (rex_port_now_ms(port) >= deadline)
            break;
        if (rex_port_wait_event(port, &event, 100U))
            CHECK(event.source == source && event.token == 1U);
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
    rex_port_close(port);
    rex_block_pool_free(&pool);
}

static void sleep_ms(long ms)
{
    poll(NULL, 0, (int)ms);
}

static void test_source_failure_notice(void)
{
    rex_port *port = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_error error;
    rex_event event;
    post_context context;
    pthread_t thread;
    rex_size written;
    char prefix[16];
    int started;
    int got = 0;
    rex_u64 deadline;

    if (rex_port_open(&port, &error) != REX_OK) {
        CHECK(0);
        return;
    }
    if (rex_source_open(&source, port, 42U, sizeof(prefix), &error) != REX_OK) {
        CHECK(0);
        rex_port_close(port);
        return;
    }
    CHECK(rex_source_write(source, "accepted-prefix", 15U, &written) == REX_OK);
    CHECK(written == 15U);
    CHECK(rex_port_poll_event(port, &event) == 1);
    context.source = source;
    started = pthread_create(&thread, NULL, poster, &context) == 0;
    CHECK(started);
    if (started) {
        /* An earlier polled notice can leave a wake byte behind. A wake
           without ready work is allowed; the new completion must still
           become observable within the deadline. */
        deadline = rex_port_now_ms(port) + 1000U;
        while (!got && rex_port_now_ms(port) < deadline)
            got = rex_port_wait_event(port, &event, 20U);
        CHECK(got == 1);
        CHECK(event.source == source && event.token == 42U);
        pthread_join(thread, NULL);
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
    rex_source_release(source);
    rex_port_close(port);
}

typedef struct {
    rex_source *source;
    rex_result result;
    rex_size available;
} space_wait;

static void *wait_for_space(void *argument)
{
    space_wait *wait = (space_wait *)argument;

    wait->result = rex_source_writable(wait->source, 16U, &wait->available, 5000U);
    return NULL;
}

static void test_capture_space_wakeup(void)
{
    unsigned cancel;

    for (cancel = 0U; cancel < 2U; ++cancel) {
        rex_port *port = NULL;
        rex_source *source = NULL;
        rex_error error;
        rex_size written;
        rex_u64 start;
        space_wait wait;
        pthread_t thread;
        int started;

        CHECK(rex_port_open(&port, &error) == REX_OK);
        CHECK(rex_source_open(&source, port, 1U, 16U, &error) == REX_OK);
        if (source == NULL) {
            rex_port_close(port);
            return;
        }
        CHECK(rex_source_write(source, "0123456789abcdef", 16U, &written) == REX_OK);
        memset(&wait, 0, sizeof(wait));
        wait.source = source;
        started = pthread_create(&thread, NULL, wait_for_space, &wait) == 0;
        CHECK(started);
        if (started) {
            sleep_ms(10);
            start = rex_port_now_ms(port);
            if (cancel)
                rex_source_cancel(source);
            else
                CHECK(rex_source_submit(source, 4U) == REX_OK);
            pthread_join(thread, NULL);
            CHECK(rex_port_now_ms(port) - start < 1000U);
            CHECK(wait.result == (cancel ? REX_ERR_CLOSED : REX_OK));
            CHECK(wait.available == (cancel ? 0U : 4U));
        }
        rex_source_release(source);
        rex_port_close(port);
    }
}

static void test_detached_stdin_release(void)
{
    rex_error error;
    rex_port *port = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    static unsigned char chunk[4096];
    rex_u32 offset;
    rex_u64 start;
    rex_u64 elapsed;

    if (access("/usr/bin/setsid", X_OK) != 0
        && access("/bin/setsid", X_OK) != 0)
        return;
    rex_error_clear(&error);
    if (rex_block_pool_init(&pool, 4096U, 8U, &error) != REX_OK) {
        CHECK(0);
        return;
    }
    if (rex_port_open(&port, &error) != REX_OK) {
        CHECK(0);
        rex_block_pool_free(&pool);
        return;
    }
    rex_port_set_block_pool(port, &pool);
    memset(&request, 0, sizeof(request));
    request.shell = "/bin/sh";
    request.command = "setsid sh -c 'sleep 2'";
    request.workdir = "/tmp";
    if (rex_source_open(&source, port, 1U, 4096U, &error) == REX_OK)
        request.source = source;
    if (source == NULL || rex_spawn(port, &request, 1U, &proc, &error) != REX_OK) {
        CHECK(0);
        rex_source_release(source);
        rex_port_close(port);
        rex_block_pool_free(&pool);
        return;
    }
    sleep_ms(200);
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
    start = rex_port_now_ms(port);
    rex_proc_release(proc);
    elapsed = rex_port_now_ms(port) - start;
    CHECK(elapsed < 1000U);
    rex_source_release(source);
    rex_port_close(port);
    rex_block_pool_free(&pool);
}

int main(void)
{
    rex_port *port = NULL;
    rex_error err;
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGPIPE, &action, NULL) == 0);
    CHECK(rex_port_open(&port, &err) == REX_OK);
    memset(&action, 0, sizeof(action));
    CHECK(sigaction(SIGPIPE, NULL, &action) == 0);
    CHECK(action.sa_handler == SIG_IGN);
    rex_port_close(port);
    test_capture_close_and_exit();
    test_source_failure_notice();
    test_capture_space_wakeup();
    test_detached_stdin_release();
    if (failures != 0) {
        fprintf(stderr, "%d posix port test failure(s)\n", failures);
        return 1;
    }
    printf("posix port tests passed\n");
    return 0;
}
