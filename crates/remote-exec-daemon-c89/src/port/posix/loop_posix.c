#define _POSIX_C_SOURCE 200112L

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

#include "rex/rex_loop.h"
#include "rex/rex_posix_test.h"
#include "rex/rex_time_raw.h"
#include "native_posix_internal.h"

/* Only this module owns the wake pipe, source queue and wait policy. The
   spawner retains child/proc ownership; the reaper callback reports whether
   owner-thread child polling is still needed, without exposing its list. */
struct rex_loop {
    rex_source_queue sources;
    int wake_read;
    int wake_write;
    rex_bool wake_valid;
    pthread_t owner_thread;
    rex_loop_reaper_fn reaper;
    void *reaper_ctx;
    rex_bool pending_children;
};

static void wake_byte(rex_loop *loop)
{
    char byte = 1;
    ssize_t result;

    if (loop == NULL || !loop->wake_valid)
        return;
    do {
        result = write(loop->wake_write, &byte, 1U);
    } while (result < 0 && errno == EINTR);
    if (result < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        rex_posix_log_failure(
            __FILE__,
            __LINE__,
            "write(loop wake)",
            errno,
            (unsigned long)loop->wake_write
        );
}

rex_result rex_loop_open(rex_loop **out, rex_error *err)
{
    rex_loop *loop;
    int pipe_fds[2];
    rex_result result;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid loop output");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    loop = (rex_loop *)calloc(1U, sizeof(*loop));
    if (loop == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "loop allocation failed");
        return REX_ERR_NOMEM;
    }
    if (pipe(pipe_fds) != 0) {
        rex_posix_fail(err, "loop wake pipe failed");
        free(loop);
        return REX_ERR_IO;
    }
    loop->wake_read = pipe_fds[0];
    loop->wake_write = pipe_fds[1];
    result = rex_posix_set_nonblocking(loop->wake_read, err);
    if (result == REX_OK)
        result = rex_posix_set_nonblocking(loop->wake_write, err);
    if (result == REX_OK)
        result = rex_posix_set_cloexec(loop->wake_read, err);
    if (result == REX_OK)
        result = rex_posix_set_cloexec(loop->wake_write, err);
    if (result == REX_OK)
        result = rex_source_queue_init(&loop->sources, err);
    if (result != REX_OK) {
        if (close(loop->wake_read) != 0)
            rex_posix_log_failure(__FILE__, __LINE__, "close(wake_read)", errno, 0UL);
        if (close(loop->wake_write) != 0)
            rex_posix_log_failure(__FILE__, __LINE__, "close(wake_write)", errno, 0UL);
        free(loop);
        return result;
    }
    loop->wake_valid = REX_TRUE;
    loop->owner_thread = pthread_self();
    *out = loop;
    return REX_OK;
}

void rex_loop_close(rex_loop *loop)
{
    if (loop == NULL)
        return;
    rex_source_queue_free(&loop->sources);
    if (loop->wake_valid) {
        if (close(loop->wake_read) != 0)
            rex_posix_log_failure(
                __FILE__,
                __LINE__,
                "close(wake_read)",
                errno,
                (unsigned long)loop->wake_read
            );
        if (close(loop->wake_write) != 0)
            rex_posix_log_failure(
                __FILE__,
                __LINE__,
                "close(wake_write)",
                errno,
                (unsigned long)loop->wake_write
            );
    }
    free(loop);
}

void rex_loop_set_reaper(rex_loop *loop, rex_loop_reaper_fn reaper, void *ctx)
{
    if (loop == NULL)
        return;
    loop->reaper = reaper;
    loop->reaper_ctx = ctx;
}

rex_source_queue *rex_loop_sources(rex_loop *loop)
{
    return loop != NULL ? &loop->sources : NULL;
}

void rex_loop_wake(rex_loop *loop)
{
    wake_byte(loop);
}

rex_result rex_loop_poll_event(rex_loop *loop, rex_event *event, rex_bool *has_event)
{
    if (has_event != NULL)
        *has_event = REX_FALSE;
    if (loop == NULL || event == NULL || has_event == NULL) {
        rex_log_fatal_error("loop", "invalid poll arguments");
        return REX_ERR_INVALID;
    }
    if (!pthread_equal(loop->owner_thread, pthread_self())) {
        rex_log_fatal_error("loop", "poll from non-owner thread");
        return REX_ERR_INVALID;
    }
    if (loop->reaper != NULL)
        loop->pending_children = loop->reaper(loop->reaper_ctx) != 0;
    if (rex_source_queue_poll(&loop->sources, &event->source, &event->token)) {
        *has_event = REX_TRUE;
    }
    return REX_OK;
}

static void drain_fd(int fd)
{
    char drain[64];

    for (;;) {
        ssize_t count = read(fd, drain, sizeof(drain));

        if (count > 0)
            continue;
        if (count < 0 && errno == EINTR)
            continue;
        break;
    }
}

#if defined(REX_PORT_TEST)
static void (*loop_test_before_poll)(void);

void rex_posix_loop_test_before_poll(void (*hook)(void))
{
    loop_test_before_poll = hook;
}
#endif

rex_result
rex_loop_wait_event(rex_loop *loop, rex_event *event, rex_u32 timeout_ms, rex_bool *has_event)
{
    struct pollfd pfds[2];
    nfds_t nfds;
    int stop_fd;
    int result;
    rex_result polled;

    if (has_event != NULL)
        *has_event = REX_FALSE;
    if (loop == NULL || event == NULL || has_event == NULL) {
        rex_log_fatal_error("loop", "invalid wait arguments");
        return REX_ERR_INVALID;
    }
    polled = rex_loop_poll_event(loop, event, has_event);
    if (polled != REX_OK || *has_event)
        return polled;
    if (timeout_ms == 0U)
        return REX_OK;
    if (timeout_ms > 2147483647U)
        timeout_ms = 2147483647U;
    stop_fd = rex_posix_stop_fd();
    /* Legacy LinuxThreads reaps on the fork owner. The installed SIGCHLD
       handler wakes the stop pipe; callers that never install it still need
       a short poll while they own live children. */
    if (loop->pending_children && stop_fd < 0 && timeout_ms > 10U)
        timeout_ms = 10U;
    pfds[0].fd = loop->wake_read;
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;
    pfds[1].fd = stop_fd;
    pfds[1].events = POLLIN;
    pfds[1].revents = 0;
    nfds = stop_fd >= 0 ? 2U : 1U;
    {
        rex_time deadline = rex_time_add(rex_time_now(), rex_duration_ms(timeout_ms));

        for (;;) {
            rex_u32 remaining;

            if (rex_stop_requested()) {
                if (stop_fd >= 0)
                    drain_fd(stop_fd);
                return REX_ERR_INTERRUPTED;
            }
#if defined(REX_PORT_TEST)
            if (loop_test_before_poll != NULL) {
                void (*hook)(void) = loop_test_before_poll;

                loop_test_before_poll = NULL;
                hook();
            }
#endif
            remaining = rex_duration_timeout_ms(rex_time_remaining(rex_time_now(), deadline));
            pfds[0].revents = 0;
            pfds[1].revents = 0;
            result = poll(pfds, nfds, (int)remaining);
            if (result >= 0)
                break;
            if (errno != EINTR) {
                rex_posix_log_failure(__FILE__, __LINE__, "poll(loop wake)", errno, 0UL);
                return REX_ERR_IO;
            }
        }
    }
    if (rex_stop_requested()) {
        if (stop_fd >= 0)
            drain_fd(stop_fd);
        return REX_ERR_INTERRUPTED;
    }
    if (result == 0)
        return rex_loop_poll_event(loop, event, has_event);
    if ((pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
        drain_fd(loop->wake_read);
    if (nfds == 2U && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
        drain_fd(stop_fd);
    return rex_loop_poll_event(loop, event, has_event);
}
