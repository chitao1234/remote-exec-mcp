#define _POSIX_C_SOURCE 200112L

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include "rex/rex_stop.h"
#include "native_posix_internal.h"

static volatile sig_atomic_t rex_stop_flag;
/* A signal can arrive after a waiter checks the flag but before poll blocks.
   The handler writes this pipe so the waiter is still woken by the signal. */
static int rex_stop_pipe[2] = {-1, -1};

static void stop_handler(int signal_number)
{
    char byte = 1;
    ssize_t ignored;

    REX_UNUSED(signal_number);
    rex_stop_flag = 1;
    if (rex_stop_pipe[1] >= 0) {
        ignored = write(rex_stop_pipe[1], &byte, 1U);
        (void)ignored;
    }
}

/* Child exit is a loop fact, not a stop request. The pipe write is the only
   async-signal-safe work needed to wake the owner. */
static void child_handler(int signal_number)
{
    char byte = 1;
    ssize_t ignored;

    REX_UNUSED(signal_number);
    if (rex_stop_pipe[1] >= 0) {
        ignored = write(rex_stop_pipe[1], &byte, 1U);
        (void)ignored;
    }
}

static rex_result ensure_stop_pipe(rex_error *err)
{
    int fds[2];
    rex_result result;

    if (rex_stop_pipe[0] >= 0)
        return REX_OK;
    if (pipe(fds) != 0) {
        rex_posix_fail(err, "stop wake pipe failed");
        return REX_ERR_IO;
    }
    result = rex_posix_set_nonblocking(fds[0], err);
    if (result == REX_OK)
        result = rex_posix_set_nonblocking(fds[1], err);
    if (result == REX_OK)
        result = rex_posix_set_cloexec(fds[0], err);
    if (result == REX_OK)
        result = rex_posix_set_cloexec(fds[1], err);
    if (result != REX_OK) {
        (void)close(fds[0]);
        (void)close(fds[1]);
        return result;
    }
    rex_stop_pipe[0] = fds[0];
    rex_stop_pipe[1] = fds[1];
    return REX_OK;
}

int rex_posix_stop_fd(void)
{
    return rex_stop_pipe[0];
}

rex_result rex_stop_install(rex_error *err)
{
    struct sigaction action;

    if (ensure_stop_pipe(err) != REX_OK)
        return REX_ERR_IO;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (sigaction(SIGTERM, &action, NULL) != 0) {
        rex_posix_fail(err, "signal(SIGTERM) installation failed");
        return REX_ERR_IO;
    }
    if (sigaction(SIGINT, &action, NULL) != 0) {
        rex_posix_fail(err, "signal(SIGINT) installation failed");
        return REX_ERR_IO;
    }
    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_IGN;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (sigaction(SIGPIPE, &action, NULL) != 0) {
        rex_posix_fail(err, "signal(SIGPIPE) installation failed");
        return REX_ERR_IO;
    }
    memset(&action, 0, sizeof(action));
    action.sa_handler = child_handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (sigaction(SIGCHLD, &action, NULL) != 0) {
        rex_posix_fail(err, "signal(SIGCHLD) installation failed");
        return REX_ERR_IO;
    }
    return REX_OK;
}

void rex_stop_reset(void)
{
    char drain[64];

    rex_stop_flag = 0;
    if (rex_stop_pipe[0] < 0)
        return;
    for (;;) {
        ssize_t count = read(rex_stop_pipe[0], drain, sizeof(drain));

        if (count > 0)
            continue;
        if (count < 0 && errno == EINTR)
            continue;
        break;
    }
}

void rex_stop_request(void)
{
    char byte = 1;
    ssize_t ignored;

    rex_stop_flag = 1;
    if (rex_stop_pipe[1] >= 0) {
        ignored = write(rex_stop_pipe[1], &byte, 1U);
        (void)ignored;
    }
}

int rex_stop_requested(void)
{
    return rex_stop_flag != 0;
}
