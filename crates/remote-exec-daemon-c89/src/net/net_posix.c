#define _POSIX_C_SOURCE 200112L

#include "rex/rex_log.h"
#include "rex/rex_net.h"
#include "rex/rex_net_test.h"
#include "rex/rex_stop.h"
#include "rex/rex_text.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct rex_net {
    int fd;
    int connecting;
};

static char net_error_text[160];

static void
net_log_errno(const char *file, int line, const char *api, int error, unsigned long value)
{
    rex_log_line log;

    rex_log_begin(&log, REX_LOG_WARN, "net", "operation failed");
    rex_log_str(&log, "api", api);
    rex_log_errno(&log, error);
    rex_log_uint(&log, "value", value);
    rex_log_str(&log, "file", file);
    rex_log_int(&log, "source_line", line);
    rex_log_flush(&log);
}

static void net_close_fd(int fd)
{
    if (close(fd) != 0)
        net_log_errno(__FILE__, __LINE__, "close", errno, (unsigned long)fd);
}

static void net_fail(rex_error *err, const char *stage)
{
    int saved = errno;
    rex_text text;
    rex_text_init(&text, net_error_text, sizeof(net_error_text));
    (void)rex_text_append(&text, stage);
    (void)rex_text_append(&text, " (errno=");
    (void)rex_text_append_long(&text, (long)saved);
    (void)rex_text_append(&text, ")");
    rex_error_set(err, REX_ERR_IO, net_error_text);
}

/* Monotonic milliseconds for bounded socket waits. */
static rex_u64 net_now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0U;
    return (rex_u64)ts.tv_sec * 1000U + (rex_u64)(ts.tv_nsec / 1000000L);
}

static rex_u32 net_remaining_ms(rex_u64 deadline)
{
    rex_u64 now = net_now_ms();
    rex_u64 remaining;

    if (now >= deadline)
        return 0U;
    remaining = deadline - now;
    return remaining > 0xFFFFFFFFU ? 0xFFFFFFFFU : (rex_u32)remaining;
}

/* Wait for readiness or timeout; a stop request returns REX_ERR_INTERRUPTED. */
static rex_result wait_fd(int fd, int writable, rex_u32 timeout_ms, rex_bool *ready, rex_error *err)
{
    rex_u64 deadline = net_now_ms() + (rex_u64)timeout_ms;

    *ready = REX_FALSE;
    for (;;) {
        fd_set set;
        struct timeval timeout;
        rex_u32 remaining;
        int result;

        if (rex_stop_requested()) {
            rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
            return REX_ERR_INTERRUPTED;
        }
        remaining = net_remaining_ms(deadline);
        FD_ZERO(&set);
        FD_SET(fd, &set);
        timeout.tv_sec = (long)(remaining / 1000U);
        timeout.tv_usec = (long)((remaining % 1000U) * 1000U);
        if (writable)
            result = select(fd + 1, NULL, &set, NULL, &timeout);
        else
            result = select(fd + 1, &set, NULL, NULL, &timeout);
        if (result > 0) {
            *ready = REX_TRUE;
            return REX_OK;
        }
        if (result == 0)
            return REX_OK;
        if (errno != EINTR) {
            net_fail(err, "socket select failed");
            return REX_ERR_IO;
        }
        /* EINTR: recompute the remaining time; stop is checked above. */
    }
}

#if defined(REX_NET_TEST)
static int net_test_force_socket_failure;
static int net_test_force_setsockopt_failure;
static unsigned net_test_setsockopt_failure_count;
static int net_test_force_pending;
static int net_test_force_timeout;
static int net_test_force_send_eintr;
static int net_test_force_so_error_query_failure;
static int net_test_force_so_error_value;
static int net_test_force_getsockname_failure;
static int net_test_force_nonblocking_failure;
static int net_test_force_listen_failure;

void rex_net_test_force_socket_failure(int enabled)
{
    net_test_force_socket_failure = enabled;
}

void rex_net_test_force_setsockopt_failure(int enabled)
{
    net_test_force_setsockopt_failure = enabled;
}

unsigned rex_net_test_setsockopt_failure_count(void)
{
    return net_test_setsockopt_failure_count;
}

void rex_net_test_force_pending(int enabled)
{
    net_test_force_pending = enabled;
}

void rex_net_test_force_timeout(int enabled)
{
    net_test_force_timeout = enabled;
}

void rex_net_test_force_so_error(int query_failed, int so_error)
{
    net_test_force_so_error_query_failure = query_failed;
    net_test_force_so_error_value = so_error;
}

void rex_net_test_force_getsockname_failure(int enabled)
{
    net_test_force_getsockname_failure = enabled;
}

void rex_net_test_force_nonblocking_failure(int enabled)
{
    net_test_force_nonblocking_failure = enabled;
}

void rex_net_test_force_listen_failure(int enabled)
{
    net_test_force_listen_failure = enabled;
}

int rex_net_test_set_send_buffer(rex_net *net, rex_u32 bytes)
{
    int value = (int)bytes;

    if (net == NULL || bytes == 0U || bytes > 0x7FFFFFFFU)
        return 0;
    return setsockopt(net->fd, SOL_SOCKET, SO_SNDBUF, &value, (socklen_t)sizeof(value)) == 0;
}

int rex_net_test_set_receive_buffer(rex_net *net, rex_u32 bytes)
{
    int value = (int)bytes;

    if (net == NULL || bytes == 0U || bytes > 0x7FFFFFFFU)
        return 0;
    return setsockopt(net->fd, SOL_SOCKET, SO_RCVBUF, &value, (socklen_t)sizeof(value)) == 0;
}

void rex_net_test_force_send_eintr(int enabled)
{
    net_test_force_send_eintr = enabled;
}

static int net_test_take_send_eintr(void)
{
    if (!net_test_force_send_eintr)
        return 0;
    net_test_force_send_eintr = 0;
    return 1;
}

int rex_net_test_wait_timeout(rex_u32 timeout_ms)
{
    rex_net *listener = NULL;
    rex_u16 port = 0U;
    rex_error err;
    rex_bool ready = REX_FALSE;
    rex_result result;

    rex_error_clear(&err);
    if (rex_net_listen("127.0.0.1", 0U, &listener, &port, &err) != REX_OK)
        return 0;
    result = wait_fd(listener->fd, 0, timeout_ms, &ready, &err);
    rex_net_close(listener);
    return result == REX_OK && !ready;
}
#endif

static int net_create_socket(void)
{
#if defined(REX_NET_TEST)
    if (net_test_force_socket_failure) {
        net_test_force_socket_failure = 0;
        errno = EMFILE;
        return -1;
    }
#endif
    return socket(AF_INET, SOCK_STREAM, 0);
}

static int net_set_reuse_address(int fd, int *option)
{
#if defined(REX_NET_TEST)
    if (net_test_force_setsockopt_failure) {
        net_test_force_setsockopt_failure = 0;
        ++net_test_setsockopt_failure_count;
        errno = EINVAL;
        return -1;
    }
#endif
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, option, (socklen_t)sizeof(*option));
}

static rex_result net_set_nonblocking(int fd, rex_error *err)
{
    int flags;

#if defined(REX_NET_TEST)
    if (net_test_force_nonblocking_failure) {
        net_test_force_nonblocking_failure = 0;
        rex_error_set(err, REX_ERR_IO, "cannot set the socket non-blocking");
        return REX_ERR_IO;
    }
#endif
    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        rex_error_set(err, REX_ERR_IO, "cannot set the socket non-blocking");
        return REX_ERR_IO;
    }
    return REX_OK;
}

rex_result rex_net_connect_begin(const char *host, rex_u16 port, rex_net **out, rex_error *err)
{
    rex_net *net;
    struct sockaddr_in address;
    int fd;

    if (out == NULL || host == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net connect");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    net = (rex_net *)calloc(1U, sizeof(*net));
    if (net == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "net allocation failed");
        return REX_ERR_NOMEM;
    }
    fd = net_create_socket();
    if (fd < 0) {
        free(net);
        net_fail(err, "socket creation failed");
        return REX_ERR_IO;
    }
    {
        int rc = fcntl(fd, F_SETFD, FD_CLOEXEC);
        if (rc < 0)
            net_log_errno(__FILE__, __LINE__, "fcntl(FD_CLOEXEC)", errno, (unsigned long)fd);
    }
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        net_close_fd(fd);
        free(net);
        rex_error_set(err, REX_ERR_INVALID, "reverse host must be an IPv4 address");
        return REX_ERR_INVALID;
    }
    if (net_set_nonblocking(fd, err) != REX_OK) {
        net_close_fd(fd);
        free(net);
        return REX_ERR_IO;
    }
#if defined(REX_NET_TEST)
    if (net_test_force_pending) {
        net->connecting = 1;
    } else
#endif
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        if (errno == EINPROGRESS || errno == EINTR) {
            net->connecting = 1;
        } else {
            net_close_fd(fd);
            free(net);
            net_fail(err, "socket connect failed");
            return REX_ERR_IO;
        }
    }
    net->fd = fd;
    *out = net;
    return REX_OK;
}

rex_result rex_net_connect_finish(rex_net *net, rex_bool *ready, rex_error *err)
{
    int error = 0;
    socklen_t length = (socklen_t)sizeof(error);
    rex_bool writable = REX_FALSE;
    rex_result result;

    if (net == NULL || ready == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net connect finish");
        return REX_ERR_INVALID;
    }
    *ready = REX_FALSE;
    if (!net->connecting) {
        *ready = REX_TRUE;
        return REX_OK;
    }
#if defined(REX_NET_TEST)
    if (net_test_force_timeout)
        return REX_ERR_TIMEOUT;
#endif
#if defined(REX_NET_TEST)
    if (net_test_force_so_error_query_failure || net_test_force_so_error_value != 0) {
        writable = REX_TRUE;
    } else
#endif
    {
        result = wait_fd(net->fd, 1, 0, &writable, err);
        if (result != REX_OK)
            return result;
        if (!writable)
            return REX_OK;
    }
    {
        int query_result;
        int query_error = 0;

#if defined(REX_NET_TEST)
        if (net_test_force_so_error_query_failure) {
            query_result = -1;
            query_error = EINVAL;
            net_test_force_so_error_query_failure = 0;
        } else if (net_test_force_so_error_value != 0) {
            query_result = 0;
            error = net_test_force_so_error_value;
            net_test_force_so_error_value = 0;
        } else
#endif
        {
            query_result = getsockopt(net->fd, SOL_SOCKET, SO_ERROR, &error, &length);
            if (query_result != 0)
                query_error = errno;
        }
        if (query_result != 0 || error != 0) {
            int saved = (error != 0) ? error : query_error;
            rex_text text;

            rex_text_init(&text, net_error_text, sizeof(net_error_text));
            (void)rex_text_append(&text, "socket connect failed (error=");
            (void)rex_text_append_long(&text, (long)saved);
            (void)rex_text_append(&text, ")");
            rex_error_set(err, REX_ERR_IO, net_error_text);
            return REX_ERR_IO;
        }
    }
    net->connecting = 0;
    *ready = REX_TRUE;
    return REX_OK;
}

rex_result
rex_net_listen(const char *host, rex_u16 port, rex_net **out, rex_u16 *port_out, rex_error *err)
{
    rex_net *net;
    struct sockaddr_in address;
    int option = 1;
    int fd;
    int name_result;
    int listen_result;
    socklen_t length = (socklen_t)sizeof(address);

    if (out == NULL || port_out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net listen");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    net = (rex_net *)calloc(1U, sizeof(*net));
    if (net == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "net allocation failed");
        return REX_ERR_NOMEM;
    }
    fd = net_create_socket();
    if (fd < 0) {
        free(net);
        net_fail(err, "socket creation failed");
        return REX_ERR_IO;
    }
    if (net_set_nonblocking(fd, err) != REX_OK) {
        net_close_fd(fd);
        free(net);
        return REX_ERR_IO;
    }
    {
        int rc = fcntl(fd, F_SETFD, FD_CLOEXEC);
        if (rc < 0)
            net_log_errno(__FILE__, __LINE__, "fcntl(FD_CLOEXEC)", errno, (unsigned long)fd);
    }
    {
        int rc = net_set_reuse_address(fd, &option);
        if (rc != 0)
            net_log_errno(__FILE__, __LINE__, "setsockopt(SO_REUSEADDR)", errno, (unsigned long)fd);
    }
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (host == NULL || host[0] == '\0') {
        address.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        net_close_fd(fd);
        free(net);
        rex_error_set(err, REX_ERR_INVALID, "listen host must be an IPv4 address");
        return REX_ERR_INVALID;
    }
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        net_close_fd(fd);
        free(net);
        net_fail(err, "socket bind failed");
        return REX_ERR_IO;
    }
#if defined(REX_NET_TEST)
    if (net_test_force_listen_failure) {
        net_test_force_listen_failure = 0;
        errno = EADDRINUSE;
        listen_result = -1;
    } else
#endif
        listen_result = listen(fd, 4);
    if (listen_result != 0) {
        net_close_fd(fd);
        free(net);
        net_fail(err, "socket listen failed");
        return REX_ERR_IO;
    }
#if defined(REX_NET_TEST)
    if (net_test_force_getsockname_failure) {
        net_test_force_getsockname_failure = 0;
        errno = EINVAL;
        name_result = -1;
    } else
#endif
        name_result = getsockname(fd, (struct sockaddr *)&address, &length);
    if (name_result != 0) {
        net_close_fd(fd);
        free(net);
        net_fail(err, "socket getsockname failed");
        return REX_ERR_IO;
    }
    net->fd = fd;
    *port_out = ntohs(address.sin_port);
    *out = net;
    return REX_OK;
}

rex_result rex_net_accept(rex_net *listener, rex_u32 timeout_ms, rex_net **out, rex_error *err)
{
    rex_net *net;
    int fd;
    rex_bool ready = REX_FALSE;
    rex_result result;

    if (listener == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net accept");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    result = wait_fd(listener->fd, 0, timeout_ms, &ready, err);
    if (result != REX_OK)
        return result;
    if (!ready) {
        rex_error_set(err, REX_ERR_TIMEOUT, "socket accept timed out");
        return REX_ERR_TIMEOUT;
    }
    for (;;) {
        fd = accept(listener->fd, NULL, NULL);
        if (fd >= 0)
            break;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            rex_error_set(err, REX_ERR_TIMEOUT, "socket accept would block");
            return REX_ERR_TIMEOUT;
        }
        if (errno != EINTR) {
            net_fail(err, "socket accept failed");
            return REX_ERR_IO;
        }
        if (rex_stop_requested()) {
            rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
            return REX_ERR_INTERRUPTED;
        }
    }
    {
        int rc = fcntl(fd, F_SETFD, FD_CLOEXEC);
        if (rc < 0)
            net_log_errno(__FILE__, __LINE__, "fcntl(FD_CLOEXEC)", errno, (unsigned long)fd);
    }
    if (net_set_nonblocking(fd, err) != REX_OK) {
        net_close_fd(fd);
        rex_error_set(err, REX_ERR_AGAIN, "accepted socket initialization failed");
        return REX_ERR_AGAIN;
    }
    net = (rex_net *)calloc(1U, sizeof(*net));
    if (net == NULL) {
        net_close_fd(fd);
        rex_error_set(err, REX_ERR_NOMEM, "net allocation failed");
        return REX_ERR_NOMEM;
    }
    net->fd = fd;
    *out = net;
    return REX_OK;
}

rex_result rex_net_wait_writable(rex_net *net, rex_u32 timeout_ms, rex_error *err)
{
    rex_bool ready = REX_FALSE;
    rex_result result;

    if (net == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net socket");
        return REX_ERR_INVALID;
    }
    result = wait_fd(net->fd, 1, timeout_ms, &ready, err);
    if (result != REX_OK)
        return result;
    if (!ready) {
        rex_error_set(err, REX_ERR_TIMEOUT, "socket send timed out");
        return REX_ERR_TIMEOUT;
    }
    return REX_OK;
}

rex_result rex_net_wait_readable(rex_net *net, rex_u32 timeout_ms, rex_error *err)
{
    rex_bool ready = REX_FALSE;
    rex_result result;

    if (net == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net socket");
        return REX_ERR_INVALID;
    }
    result = wait_fd(net->fd, 0, timeout_ms, &ready, err);
    if (result != REX_OK)
        return result;
    if (!ready) {
        rex_error_set(err, REX_ERR_TIMEOUT, "socket receive timed out");
        return REX_ERR_TIMEOUT;
    }
    return REX_OK;
}

rex_result
rex_net_send_partial(rex_net *net, const void *data, rex_size len, rex_size *sent, rex_error *err)
{
    ssize_t written;

    if (sent != NULL)
        *sent = 0U;
    if (net == NULL || sent == NULL || (data == NULL && len != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net send");
        return REX_ERR_INVALID;
    }
    if (len == 0U)
        return REX_OK;
    for (;;) {
        if (rex_stop_requested()) {
            rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
            return REX_ERR_INTERRUPTED;
        }
#if defined(REX_NET_TEST)
        if (net_test_take_send_eintr()) {
            errno = EINTR;
            written = -1;
        } else
#endif
            written = send(net->fd, data, len, 0);
        if (written >= 0)
            break;
        if (errno != EINTR)
            break;
        if (rex_stop_requested()) {
            rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
            return REX_ERR_INTERRUPTED;
        }
    }
    if (written < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            rex_error_set(err, REX_ERR_AGAIN, "socket send would block");
            return REX_ERR_AGAIN;
        }
        net_fail(err, "socket send failed");
        return REX_ERR_IO;
    }
    if (written == 0) {
        rex_error_set(err, REX_ERR_CLOSED, "socket send closed");
        return REX_ERR_CLOSED;
    }
    *sent = (rex_size)written;
    return REX_OK;
}

rex_result rex_net_recv(
    rex_net *net,
    void *data,
    rex_size capacity,
    rex_size *got,
    rex_u32 timeout_ms,
    rex_error *err
)
{
    ssize_t count;

    if (got != NULL)
        *got = 0U;
    if (net == NULL || data == NULL || got == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net recv");
        return REX_ERR_INVALID;
    }
    {
        rex_bool ready = REX_FALSE;
        rex_result result = wait_fd(net->fd, 0, timeout_ms, &ready, err);

        if (result != REX_OK)
            return result;
        if (!ready) {
            rex_error_set(err, REX_ERR_TIMEOUT, "socket receive timed out");
            return REX_ERR_TIMEOUT;
        }
    }
    for (;;) {
        count = recv(net->fd, data, capacity, 0);
        if (count >= 0)
            break;
        if (errno != EINTR) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return REX_ERR_TIMEOUT;
            net_fail(err, "socket recv failed");
            return REX_ERR_IO;
        }
        if (rex_stop_requested()) {
            rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
            return REX_ERR_INTERRUPTED;
        }
    }
    *got = (rex_size)count;
    return REX_OK;
}

void rex_net_close(rex_net *net)
{
    if (net == NULL)
        return;
    if (net->fd >= 0) {
        int rc = close(net->fd);
        if (rc != 0)
            net_log_errno(__FILE__, __LINE__, "close", errno, (unsigned long)net->fd);
    }
    free(net);
}
