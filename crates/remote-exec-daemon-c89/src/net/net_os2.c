#include <errno.h>
#include <nerrno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>
#include <types.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <io.h>

#include "rex/rex_log.h"
#include "rex/rex_net.h"
#include "rex/rex_net_test.h"
#include "rex/rex_stop.h"
#include "rex/rex_text.h"

struct rex_net {
    int fd;
    int connecting;
};

static int net_initialized;
static char net_error_text[128];

/* The classic 16-bit TCP/IP stack rejects large single sends with EFAULT.
   Keep each call well below 64 KiB and let the caller loop. */
#define REX_OS2_SEND_CHUNK 16384U

static void
net_log_failure(const char *file, int line, const char *api, int code, unsigned long value)
{
    rex_log_line log;

    rex_log_begin(&log, REX_LOG_WARN, "net", "operation failed");
    rex_log_str(&log, "api", api);
    rex_log_int(&log, "code", code);
    rex_log_errno(&log, errno);
    rex_log_uint(&log, "value", value);
    rex_log_str(&log, "file", file);
    rex_log_int(&log, "source_line", line);
    rex_log_flush(&log);
}

static void net_close_fd(int fd)
{
    int rc = soclose(fd);

    if (rc != 0)
        net_log_failure(__FILE__, __LINE__, "soclose", sock_errno(), (unsigned long)fd);
}

static void net_fail(rex_error *err, const char *stage, int code)
{
    int saved_errno = errno;
    rex_text text;
    rex_text_init(&text, net_error_text, sizeof(net_error_text));
    (void)rex_text_append(&text, stage);
    (void)rex_text_append(&text, " (sock_errno=");
    (void)rex_text_append_long(&text, (long)code);
    (void)rex_text_append(&text, ", errno=");
    (void)rex_text_append_long(&text, (long)saved_errno);
    (void)rex_text_append(&text, ")");
    rex_error_set(err, REX_ERR_IO, net_error_text);
}

static int net_ensure_init(rex_error *err)
{
    int result;

    if (net_initialized)
        return 1;
    result = sock_init();
    if (result != 0) {
        net_fail(err, "socket stack initialization failed", result);
        return 0;
    }
    net_initialized = 1;
    return 1;
}

/* The classic stack libraries do not export htonl/htons/ntohl/ntohs.
   OS/2 32-bit is little-endian, so byte swapping is sufficient. */
static rex_u16 net_swap16(rex_u16 value)
{
    return (rex_u16)((rex_u16)(value << 8U) | (rex_u16)(value >> 8U));
}

/* OS/2 select has no self-pipe wakeup. Wait in slices so a stop request
   issued by another thread or a signal handler is observed promptly. */
#define REX_OS2_NET_WAIT_SLICE 100U

static rex_u32 net_slice(rex_u32 remaining)
{
    return remaining > REX_OS2_NET_WAIT_SLICE ? REX_OS2_NET_WAIT_SLICE : remaining;
}

/* Waits for readiness or timeout. A stop request returns REX_ERR_INTERRUPTED;
   the timeout is measured from the original call, not restarted on EINTR. */
static rex_result wait_fd(int fd, int writable, rex_u32 timeout_ms, int *ready, rex_error *err)
{
    rex_u32 remaining = timeout_ms;

    *ready = 0;
    for (;;) {
        fd_set set;
        struct timeval timeout;
        rex_u32 slice;
        int result;

        if (rex_stop_requested()) {
            rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
            return REX_ERR_INTERRUPTED;
        }
        slice = net_slice(remaining);
        FD_ZERO(&set);
        FD_SET(fd, &set);
        timeout.tv_sec = (long)(slice / 1000U);
        timeout.tv_usec = (long)((slice % 1000U) * 1000U);
        if (writable)
            result = select(fd + 1, NULL, &set, NULL, &timeout);
        else
            result = select(fd + 1, &set, NULL, NULL, &timeout);
        if (result > 0) {
            *ready = 1;
            return REX_OK;
        }
        if (result == 0) {
            if (remaining <= slice)
                return REX_OK;
            remaining -= slice;
            continue;
        }
        if (sock_errno() != SOCEINTR) {
            net_fail(err, "socket select failed", sock_errno());
            return REX_ERR_IO;
        }
        /* A signal interrupted the wait; the next iteration checks stop. */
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
    return setsockopt(net->fd, SOL_SOCKET, SO_SNDBUF, (char *)&value, (int)sizeof(value)) == 0;
}

int rex_net_test_set_receive_buffer(rex_net *net, rex_u32 bytes)
{
    int value = (int)bytes;

    if (net == NULL || bytes == 0U || bytes > 0x7FFFFFFFU)
        return 0;
    return setsockopt(net->fd, SOL_SOCKET, SO_RCVBUF, (char *)&value, (int)sizeof(value)) == 0;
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
    int ready = 0;

    rex_error_clear(&err);
    if (rex_net_listen("127.0.0.1", 0U, &listener, &port, &err) != REX_OK)
        return 0;
    if (wait_fd(listener->fd, 0, timeout_ms, &ready, &err) != REX_OK)
        ready = 1;
    rex_net_close(listener);
    return ready == 0;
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
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (char *)option, (int)sizeof(*option));
}

static rex_result net_set_nonblocking(int fd, rex_error *err)
{
    int enabled = 1;

#if defined(REX_NET_TEST)
    if (net_test_force_nonblocking_failure) {
        net_test_force_nonblocking_failure = 0;
        rex_error_set(err, REX_ERR_IO, "cannot set the socket non-blocking");
        return REX_ERR_IO;
    }
#endif
    if (ioctl(fd, FIONBIO, (char *)&enabled, (int)sizeof(enabled)) < 0) {
        rex_error_set(err, REX_ERR_IO, "cannot set the socket non-blocking");
        return REX_ERR_IO;
    }
    return REX_OK;
}

rex_result rex_net_connect_begin(const char *host, rex_u16 port, rex_net **out, rex_error *err)
{
    rex_net *net;
    struct sockaddr_in address;
    unsigned long parsed;
    int fd;

    if (out == NULL || host == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net connect");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    if (!net_ensure_init(err))
        return REX_ERR_IO;
    net = (rex_net *)calloc(1U, sizeof(*net));
    if (net == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "net allocation failed");
        return REX_ERR_NOMEM;
    }
    fd = net_create_socket();
    if (fd < 0) {
        free(net);
        rex_error_set(err, REX_ERR_IO, "socket creation failed");
        return REX_ERR_IO;
    }
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = net_swap16(port);
    parsed = inet_addr((char *)host);
    if (parsed == INADDR_NONE) {
        net_close_fd(fd);
        free(net);
        rex_error_set(err, REX_ERR_INVALID, "reverse host must be an IPv4 address");
        return REX_ERR_INVALID;
    }
    address.sin_addr.s_addr = parsed;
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
        int code = sock_errno();

        if (code == SOCEINPROGRESS || code == SOCEWOULDBLOCK) {
            net->connecting = 1;
        } else {
            net_fail(err, "socket connect failed", code);
            net_close_fd(fd);
            free(net);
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
    int length;
    int writable = 0;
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
        writable = 1;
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

        length = (int)sizeof(error);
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
            query_result = getsockopt(net->fd, SOL_SOCKET, SO_ERROR, (char *)&error, &length);
            if (query_result != 0)
                query_error = sock_errno();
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
    unsigned long parsed;
    int option = 1;
    int length;
    int fd;
    int name_result;
    int name_error = 0;
    int listen_result;
    int listen_error = 0;

    if (out == NULL || port_out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net listen");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    if (!net_ensure_init(err))
        return REX_ERR_IO;
    net = (rex_net *)calloc(1U, sizeof(*net));
    if (net == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "net allocation failed");
        return REX_ERR_NOMEM;
    }
    fd = net_create_socket();
    if (fd < 0) {
        free(net);
        rex_error_set(err, REX_ERR_IO, "socket creation failed");
        return REX_ERR_IO;
    }
    if (net_set_nonblocking(fd, err) != REX_OK) {
        net_close_fd(fd);
        free(net);
        return REX_ERR_IO;
    }
    {
        int rc = net_set_reuse_address(fd, &option);
        if (rc != 0)
            net_log_failure(
                __FILE__,
                __LINE__,
                "setsockopt(SO_REUSEADDR)",
                sock_errno(),
                (unsigned long)fd
            );
    }
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = net_swap16(port);
    if (host == NULL || host[0] == '\0') {
        address.sin_addr.s_addr = 0UL;
    } else {
        parsed = inet_addr((char *)host);
        if (parsed == INADDR_NONE) {
            net_close_fd(fd);
            free(net);
            rex_error_set(err, REX_ERR_INVALID, "listen host must be an IPv4 address");
            return REX_ERR_INVALID;
        }
        address.sin_addr.s_addr = parsed;
    }
    length = (int)sizeof(address);
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        net_fail(err, "socket bind failed", sock_errno());
        net_close_fd(fd);
        free(net);
        return REX_ERR_IO;
    }
#if defined(REX_NET_TEST)
    if (net_test_force_listen_failure) {
        net_test_force_listen_failure = 0;
        listen_result = -1;
        listen_error = SOCEADDRINUSE;
    } else
#endif
    {
        listen_result = listen(fd, 4);
        if (listen_result != 0)
            listen_error = sock_errno();
    }
    if (listen_result != 0) {
        net_fail(err, "socket listen failed", listen_error);
        net_close_fd(fd);
        free(net);
        return REX_ERR_IO;
    }
#if defined(REX_NET_TEST)
    if (net_test_force_getsockname_failure) {
        net_test_force_getsockname_failure = 0;
        name_result = -1;
        name_error = SOCEINVAL;
    } else
#endif
    {
        name_result = getsockname(fd, (struct sockaddr *)&address, &length);
        if (name_result != 0)
            name_error = sock_errno();
    }
    if (name_result != 0) {
        net_fail(err, "socket getsockname failed", name_error);
        net_close_fd(fd);
        free(net);
        return REX_ERR_IO;
    }
    net->fd = fd;
    *port_out = net_swap16(address.sin_port);
    *out = net;
    return REX_OK;
}

rex_result rex_net_accept(rex_net *listener, rex_u32 timeout_ms, rex_net **out, rex_error *err)
{
    rex_net *net;
    struct sockaddr_in address;
    int length;
    int fd;
    int ready;
    rex_result waited;

    if (listener == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net accept");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    waited = wait_fd(listener->fd, 0, timeout_ms, &ready, err);
    if (waited != REX_OK)
        return waited;
    if (ready == 0) {
        rex_error_set(err, REX_ERR_TIMEOUT, "socket accept timed out");
        return REX_ERR_TIMEOUT;
    }
    length = (int)sizeof(address);
    for (;;) {
        fd = accept(listener->fd, (struct sockaddr *)&address, &length);
        if (fd >= 0 || sock_errno() != SOCEINTR)
            break;
        if (rex_stop_requested()) {
            rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
            return REX_ERR_INTERRUPTED;
        }
    }
    if (fd < 0) {
        if (sock_errno() == SOCEWOULDBLOCK) {
            rex_error_set(err, REX_ERR_TIMEOUT, "socket accept would block");
            return REX_ERR_TIMEOUT;
        }
        net_fail(err, "socket accept failed", sock_errno());
        return REX_ERR_IO;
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
    int ready;
    rex_result waited;

    if (net == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net socket");
        return REX_ERR_INVALID;
    }
    waited = wait_fd(net->fd, 1, timeout_ms, &ready, err);
    if (waited != REX_OK)
        return waited;
    if (ready == 0) {
        rex_error_set(err, REX_ERR_TIMEOUT, "socket send timed out");
        return REX_ERR_TIMEOUT;
    }
    return REX_OK;
}

rex_result rex_net_wait_readable(rex_net *net, rex_u32 timeout_ms, rex_error *err)
{
    int ready;
    rex_result waited;

    if (net == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net socket");
        return REX_ERR_INVALID;
    }
    waited = wait_fd(net->fd, 0, timeout_ms, &ready, err);
    if (waited != REX_OK)
        return waited;
    if (ready == 0) {
        rex_error_set(err, REX_ERR_TIMEOUT, "socket receive timed out");
        return REX_ERR_TIMEOUT;
    }
    return REX_OK;
}

rex_result
rex_net_send_partial(rex_net *net, const void *data, rex_size len, rex_size *sent, rex_error *err)
{
    int written;

    if (sent != NULL)
        *sent = 0U;
    if (net == NULL || sent == NULL || (data == NULL && len != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net send");
        return REX_ERR_INVALID;
    }
    if (len == 0U)
        return REX_OK;
    if (len > REX_OS2_SEND_CHUNK)
        len = REX_OS2_SEND_CHUNK;
    for (;;) {
        int code;

        if (rex_stop_requested()) {
            rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
            return REX_ERR_INTERRUPTED;
        }
#if defined(REX_NET_TEST)
        if (net_test_take_send_eintr()) {
            written = -1;
            code = SOCEINTR;
        } else
#endif
        {
            written = send(net->fd, (char *)data, (int)len, 0);
            code = written < 0 ? sock_errno() : 0;
        }
        if (written >= 0)
            break;
        if (code == SOCEINTR)
            continue;
        if (code == SOCEWOULDBLOCK) {
            rex_error_set(err, REX_ERR_AGAIN, "socket send would block");
            return REX_ERR_AGAIN;
        }
        net_fail(err, "socket send failed", code);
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
    int count;

    if (got != NULL)
        *got = 0U;
    if (net == NULL || data == NULL || got == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net recv");
        return REX_ERR_INVALID;
    }
    for (;;) {
        int ready;
        rex_result waited = wait_fd(net->fd, 0, timeout_ms, &ready, err);
        int code;

        if (waited != REX_OK)
            return waited;
        if (ready == 0) {
            rex_error_set(err, REX_ERR_TIMEOUT, "socket receive timed out");
            return REX_ERR_TIMEOUT;
        }
        count = recv(net->fd, (char *)data, (int)capacity, 0);
        if (count >= 0)
            break;
        code = sock_errno();
        if (code == SOCEINTR) {
            if (rex_stop_requested()) {
                rex_error_set(err, REX_ERR_INTERRUPTED, "stop requested");
                return REX_ERR_INTERRUPTED;
            }
            continue;
        }
        if (code == SOCEWOULDBLOCK)
            return REX_ERR_TIMEOUT;
        net_fail(err, "socket recv failed", code);
        return REX_ERR_IO;
    }
    *got = (rex_size)count;
    return REX_OK;
}

void rex_net_close(rex_net *net)
{
    if (net == NULL)
        return;
    /* SO32DLL sockets are independent of the Watcom CRT file handles. */
    if (net->fd >= 0)
        net_close_fd(net->fd);
    free(net);
}
