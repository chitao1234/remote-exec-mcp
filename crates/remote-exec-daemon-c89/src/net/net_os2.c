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

#include "rex/rex_net.h"

struct rex_net {
    int fd;
};

static int net_initialized;
static char net_error_text[128];

static int net_expected_failure(const char *api, int code)
{
    if ((strcmp(api, "DosQueryFHState") == 0
         || strcmp(api, "DosSetFHState") == 0)
        && code == ERROR_INVALID_HANDLE)
        return 1;
    return 0;
}

static void net_log_failure(
    const char *file,
    int line,
    const char *api,
    int code,
    unsigned long value
)
{
    if (net_expected_failure(api, code))
        return;
    fprintf(
        stderr,
        "os2 net %s failed code=%d errno=%d value=%lu at %s:%d\n",
        api,
        code,
        errno,
        value,
        file,
        line
    );
}

static void net_close_fd(int fd)
{
    int rc = soclose(fd);

    if (rc != 0)
        net_log_failure(__FILE__, __LINE__, "soclose", sock_errno(), (unsigned long)fd);
}

static void net_fail(rex_error *err, const char *stage, int code)
{
    snprintf(
        net_error_text,
        sizeof(net_error_text),
        "%s (sock_errno=%d, errno=%d)",
        stage,
        code,
        errno
    );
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

/* 1 = ready, 0 = timeout, -1 = error. */
static int wait_fd(int fd, int writable, rex_u32 timeout_ms, rex_error *err)
{
    fd_set set;
    struct timeval timeout;
    int result;

    FD_ZERO(&set);
    FD_SET(fd, &set);
    timeout.tv_sec = (long)(timeout_ms / 1000U);
    timeout.tv_usec = (long)((timeout_ms % 1000U) * 1000U);
    if (writable)
        result = select(fd + 1, NULL, &set, NULL, &timeout);
    else
        result = select(fd + 1, &set, NULL, NULL, &timeout);
    if (result > 0)
        return 1;
    if (result == 0)
        return 0;
    if (errno == EINTR)
        return wait_fd(fd, writable, timeout_ms, err);
    net_fail(err, "socket select failed", sock_errno());
    return -1;
}

rex_result rex_net_connect(
    const char *host,
    rex_u16 port,
    rex_u32 timeout_ms,
    rex_net **out,
    rex_error *err
)
{
    rex_net *net;
    struct sockaddr_in address;
    unsigned long parsed;
    int fd;

    (void)timeout_ms;
    if (out == NULL || host == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net connect");
        return REX_ERR_INVALID;
    }
    if (!net_ensure_init(err))
        return REX_ERR_IO;
    net = (rex_net *)calloc(1U, sizeof(*net));
    if (net == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "net allocation failed");
        return REX_ERR_NOMEM;
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        free(net);
        rex_error_set(err, REX_ERR_IO, "socket creation failed");
        return REX_ERR_IO;
    }
    /* A spawned helper must not inherit the daemon's network socket. */
    {
        ULONG state = 0U;
        APIRET rc = DosQueryFHState(fd, &state);
        if (rc != NO_ERROR) {
            net_log_failure(__FILE__, __LINE__, "DosQueryFHState", (int)rc, (unsigned long)fd);
            state = 0U;
        }
        rc = DosSetFHState(fd, state | OPEN_FLAGS_NOINHERIT);
        if (rc != NO_ERROR)
            net_log_failure(__FILE__, __LINE__, "DosSetFHState", (int)rc, (unsigned long)fd);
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
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        net_fail(err, "socket connect failed", sock_errno());
        net_close_fd(fd);
        free(net);
        return REX_ERR_IO;
    }
    net->fd = fd;
    *out = net;
    return REX_OK;
}

rex_result rex_net_listen(
    const char *host,
    rex_u16 port,
    rex_net **out,
    rex_u16 *port_out,
    rex_error *err
)
{
    rex_net *net;
    struct sockaddr_in address;
    unsigned long parsed;
    int option = 1;
    int length;
    int fd;

    if (out == NULL || port_out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net listen");
        return REX_ERR_INVALID;
    }
    if (!net_ensure_init(err))
        return REX_ERR_IO;
    net = (rex_net *)calloc(1U, sizeof(*net));
    if (net == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "net allocation failed");
        return REX_ERR_NOMEM;
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        free(net);
        rex_error_set(err, REX_ERR_IO, "socket creation failed");
        return REX_ERR_IO;
    }
    {
        ULONG state = 0U;
        APIRET rc = DosQueryFHState(fd, &state);
        if (rc != NO_ERROR) {
            net_log_failure(__FILE__, __LINE__, "DosQueryFHState", (int)rc, (unsigned long)fd);
            state = 0U;
        }
        rc = DosSetFHState(fd, state | OPEN_FLAGS_NOINHERIT);
        if (rc != NO_ERROR)
            net_log_failure(__FILE__, __LINE__, "DosSetFHState", (int)rc, (unsigned long)fd);
    }
    {
        int rc = setsockopt(
            fd,
            SOL_SOCKET,
            SO_REUSEADDR,
            (char *)&option,
            (int)sizeof(option)
        );
        if (rc != 0)
            net_log_failure(__FILE__, __LINE__, "setsockopt(SO_REUSEADDR)", sock_errno(), (unsigned long)fd);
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
    if (listen(fd, 4) != 0) {
        net_fail(err, "socket listen failed", sock_errno());
        net_close_fd(fd);
        free(net);
        return REX_ERR_IO;
    }
    if (getsockname(fd, (struct sockaddr *)&address, &length) != 0) {
        net_fail(err, "socket getsockname failed", sock_errno());
        net_close_fd(fd);
        free(net);
        return REX_ERR_IO;
    }
    net->fd = fd;
    *port_out = net_swap16(address.sin_port);
    *out = net;
    return REX_OK;
}

rex_result rex_net_accept(
    rex_net *listener,
    rex_u32 timeout_ms,
    rex_net **out,
    rex_error *err
)
{
    rex_net *net;
    struct sockaddr_in address;
    int length;
    int fd;
    int ready;

    if (listener == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net accept");
        return REX_ERR_INVALID;
    }
    ready = wait_fd(listener->fd, 0, timeout_ms, err);
    if (ready == 0) {
        rex_error_set(err, REX_ERR_TIMEOUT, "socket accept timed out");
        return REX_ERR_TIMEOUT;
    }
    if (ready < 0)
        return REX_ERR_IO;
    length = (int)sizeof(address);
    do {
        fd = accept(listener->fd, (struct sockaddr *)&address, &length);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        net_fail(err, "socket accept failed", sock_errno());
        return REX_ERR_IO;
    }
    {
        ULONG state = 0U;
        APIRET rc = DosQueryFHState(fd, &state);
        if (rc != NO_ERROR) {
            net_log_failure(__FILE__, __LINE__, "DosQueryFHState", (int)rc, (unsigned long)fd);
            state = 0U;
        }
        rc = DosSetFHState(fd, state | OPEN_FLAGS_NOINHERIT);
        if (rc != NO_ERROR)
            net_log_failure(__FILE__, __LINE__, "DosSetFHState", (int)rc, (unsigned long)fd);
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

rex_result rex_net_set_nonblocking(rex_net *net, rex_error *err)
{
    int enabled = 1;

    if (net == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net socket");
        return REX_ERR_INVALID;
    }
    if (ioctl(net->fd, FIONBIO, (char *)&enabled, (int)sizeof(enabled)) < 0) {
        rex_error_set(err, REX_ERR_IO, "cannot set the socket non-blocking");
        return REX_ERR_IO;
    }
    return REX_OK;
}

rex_result rex_net_send_partial(
    rex_net *net,
    const void *data,
    rex_size len,
    rex_size *sent,
    rex_error *err
)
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
    if (len > 0x7FFFFFFFU)
        len = 0x7FFFFFFFU;
    for (;;) {
        written = send(net->fd, (char *)data, (int)len, 0);
        if (written < 0 && errno == EINTR)
            continue;
        break;
    }
    if (written < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return REX_ERR_AGAIN;
        net_fail(err, "socket send failed", sock_errno());
        return REX_ERR_IO;
    }
    if (written == 0) {
        rex_error_set(err, REX_ERR_CLOSED, "socket send closed");
        return REX_ERR_CLOSED;
    }
    *sent = (rex_size)written;
    return REX_OK;
}

rex_result rex_net_send_all(rex_net *net, const void *data, rex_size len, rex_error *err)
{
    const rex_u8 *bytes = (const rex_u8 *)data;
    rex_size offset = 0U;

    if (net == NULL || (data == NULL && len != 0U)) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net send");
        return REX_ERR_INVALID;
    }
    while (offset < len) {
        int written = send(
            net->fd,
            (char *)bytes + offset,
            (int)(len - offset),
            0
        );
        if (written < 0) {
            if (errno == EINTR)
                continue;
            net_fail(err, "socket send failed", sock_errno());
            return REX_ERR_IO;
        }
        if (written == 0) {
            rex_error_set(err, REX_ERR_IO, "socket send closed");
            return REX_ERR_IO;
        }
        offset += (rex_size)written;
    }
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
    {
        int ready = wait_fd(net->fd, 0, timeout_ms, err);
        if (ready == 0) {
            rex_error_set(err, REX_ERR_TIMEOUT, "socket receive timed out");
            return REX_ERR_TIMEOUT;
        }
        if (ready < 0)
            return REX_ERR_IO;
    }
    count = recv(net->fd, (char *)data, (int)capacity, 0);
    if (count < 0) {
        if (errno == EINTR)
            return rex_net_recv(net, data, capacity, got, timeout_ms, err);
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return REX_ERR_TIMEOUT;
        net_fail(err, "socket recv failed", sock_errno());
        return REX_ERR_IO;
    }
    *got = (rex_size)count;
    return REX_OK;
}

void rex_net_close(rex_net *net)
{
    if (net == NULL)
        return;
    if (net->fd >= 0)
        close(net->fd);
    free(net);
}
