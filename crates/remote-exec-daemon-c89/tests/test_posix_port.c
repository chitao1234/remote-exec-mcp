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
    if (failures != 0) {
        fprintf(stderr, "%d posix port test failure(s)\n", failures);
        return 1;
    }
    printf("posix port tests passed\n");
    return 0;
}
