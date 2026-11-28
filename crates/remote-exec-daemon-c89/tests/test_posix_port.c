#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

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
    struct timespec delay;
    rex_event event;

    delay.tv_sec = 0;
    delay.tv_nsec = 10000000L;
    nanosleep(&delay, NULL);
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

int main(void)
{
    rex_port *port;
    rex_error err;
    post_context context;
    pthread_t thread;
    rex_event event;

    CHECK(rex_port_open(&port, &err) == REX_OK);
    context.port = port;
    CHECK(pthread_create(&thread, NULL, poster, &context) == 0);
    memset(&event, 0, sizeof(event));
    CHECK(rex_port_wait_event(port, &event, 1000U) == 1);
    CHECK(event.type == REX_EVENT_OUTPUT);
    CHECK(event.token == 42U);
    pthread_join(thread, NULL);
    rex_port_close(port);
    test_eof_once();
    if (failures != 0) {
        fprintf(stderr, "%d posix port test failure(s)\n", failures);
        return 1;
    }
    printf("posix port tests passed\n");
    return 0;
}
