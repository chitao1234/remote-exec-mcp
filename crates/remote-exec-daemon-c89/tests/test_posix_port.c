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
    rex_port *port;
} post_context;

static void *poster(void *argument)
{
    post_context *context = (post_context *)argument;
    rex_event event;

    poll(NULL, 0, 10);
    memset(&event, 0, sizeof(event));
    event.type = REX_EVENT_OUTPUT;
    event.token = 42U;
    rex_port_post_event(context->port, &event, NULL);
    return NULL;
}

static void test_eof_once(void)
{
    rex_error error;
    rex_port *port = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_event event;
    unsigned eof = 0U;
    unsigned index;
    int exited = 0;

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
    request.command = "exit 0";
    request.workdir = "/tmp";
    if (rex_spawn(port, &request, 1U, &proc, &error) != REX_OK) {
        CHECK(0);
        rex_port_close(port);
        rex_block_pool_free(&pool);
        return;
    }
    for (index = 0U; index < 50U; ++index) {
        int got = rex_port_wait_event(port, &event, 100U);

        if (got == 1) {
            if (event.type == REX_EVENT_OUTPUT_EOF)
                ++eof;
            if (event.type == REX_EVENT_EXIT)
                exited = 1;
            if (event.block != NULL)
                rex_block_release(&pool, event.block);
        } else if (exited) {
            break;
        }
    }
    CHECK(exited == 1);
    CHECK(eof == 1U);
    rex_proc_release(proc);
    rex_port_close(port);
    rex_block_pool_free(&pool);
}

static void sleep_ms(long ms)
{
    poll(NULL, 0, (int)ms);
}

static void test_capture_post_failure(void)
{
    unsigned with_prefix;

    for (with_prefix = 0U; with_prefix < 2U; ++with_prefix) {
        rex_port *port = NULL;
        rex_block_pool pool;
        rex_spawn_req request;
        rex_proc *proc = NULL;
        rex_error error;
        rex_event event;
        rex_block *prefix = NULL;
        rex_block *blocks[8];
        rex_u64 deadline;
        unsigned count;
        unsigned outputs = 0U;
        unsigned eof = 0U;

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
        if (!with_prefix)
            rex_port_test_fail_output_posts(port, 1U);
        memset(&request, 0, sizeof(request));
        request.shell = "/bin/sh";
        request.command = "printf 0123456789abcdef0123456789abcdef";
        request.output_window_bytes = 16U;
        if (rex_spawn(port, &request, 1U, &proc, &error) != REX_OK) {
            CHECK(0);
            rex_port_close(port);
            rex_block_pool_free(&pool);
            return;
        }
        deadline = rex_port_now_ms(port) + 2000U;
        if (with_prefix) {
            while (rex_port_now_ms(port) < deadline && prefix == NULL) {
                if (!rex_port_wait_event(port, &event, 10U))
                    continue;
                if (event.type == REX_EVENT_OUTPUT) {
                    prefix = event.block;
                    CHECK(prefix->len == 16U);
                    CHECK(memcmp(prefix->data, "0123456789abcdef", 16U) == 0);
                }
            }
            CHECK(prefix != NULL);
            rex_port_test_fail_output_posts(port, 1U);
            rex_proc_output_advance(proc, 16U);
            /* The failed next post must not hide this accepted prefix.
               Its consumption, unlike submission, does not grant credit. */
            sleep_ms(50);
            CHECK(!rex_proc_output_failed(proc));
            if (prefix != NULL) {
                rex_proc_output_consumed(proc, prefix->len);
                rex_block_release(&pool, prefix);
            }
        }
        while (rex_port_now_ms(port) < deadline && !rex_proc_output_failed(proc)) {
            if (!rex_port_wait_event(port, &event, 10U))
                continue;
            if (event.type == REX_EVENT_OUTPUT) {
                ++outputs;
                rex_proc_output_consumed(proc, event.block->len);
                rex_block_release(&pool, event.block);
            } else if (event.type == REX_EVENT_OUTPUT_EOF) {
                ++eof;
            }
        }
        CHECK(rex_proc_output_failed(proc));
        rex_proc_release(proc);
        while (rex_port_poll_event(port, &event)) {
            if (event.type == REX_EVENT_OUTPUT)
                ++outputs;
            if (event.type == REX_EVENT_OUTPUT_EOF)
                ++eof;
            if (event.block != NULL)
                rex_block_release(&pool, event.block);
        }
        CHECK(outputs == 0U);
        CHECK(eof == 0U);
        rex_port_close(port);
        for (count = 0U; count < REX_ARRAY_SIZE(blocks); ++count) {
            blocks[count] = rex_block_acquire(&pool);
            CHECK(blocks[count] != NULL);
        }
        for (count = 0U; count < REX_ARRAY_SIZE(blocks); ++count) {
            if (blocks[count] != NULL)
                rex_block_release(&pool, blocks[count]);
        }
        rex_block_pool_free(&pool);
    }
}

static void test_detached_stdin_release(void)
{
    rex_error error;
    rex_port *port = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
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
    if (rex_spawn(port, &request, 1U, &proc, &error) != REX_OK) {
        CHECK(0);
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
    rex_port_close(port);
    rex_block_pool_free(&pool);
}

int main(void)
{
    rex_port *port;
    rex_error err;
    post_context context;
    pthread_t thread;
    rex_event event;
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGPIPE, &action, NULL) == 0);
    CHECK(rex_port_open(&port, &err) == REX_OK);
    memset(&action, 0, sizeof(action));
    CHECK(sigaction(SIGPIPE, NULL, &action) == 0);
    CHECK(action.sa_handler == SIG_IGN);
    context.port = port;
    CHECK(pthread_create(&thread, NULL, poster, &context) == 0);
    memset(&event, 0, sizeof(event));
    CHECK(rex_port_wait_event(port, &event, 1000U) == 1);
    CHECK(event.type == REX_EVENT_OUTPUT);
    CHECK(event.token == 42U);
    pthread_join(thread, NULL);
    rex_port_close(port);
    test_eof_once();
    test_capture_post_failure();
    test_detached_stdin_release();
    if (failures != 0) {
        fprintf(stderr, "%d posix port test failure(s)\n", failures);
        return 1;
    }
    printf("posix port tests passed\n");
    return 0;
}
