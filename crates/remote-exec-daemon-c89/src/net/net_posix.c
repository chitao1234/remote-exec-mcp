#define _POSIX_C_SOURCE 200809L

#include "rex/rex_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

struct rex_net {
    int fd;
};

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
    rex_error_set(err, REX_ERR_IO, "socket select failed");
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
    int fd;
    int flags;
    int error = 0;
    socklen_t length = (socklen_t)sizeof(error);

    if (out == NULL || host == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net connect");
        return REX_ERR_INVALID;
    }
    signal(SIGPIPE, SIG_IGN);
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
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        close(fd);
        free(net);
        rex_error_set(err, REX_ERR_INVALID, "reverse host must be an IPv4 address");
        return REX_ERR_INVALID;
    }
    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            free(net);
            rex_error_set(err, REX_ERR_IO, "socket connect failed");
            return REX_ERR_IO;
        }
        {
            int ready = wait_fd(fd, 1, timeout_ms, err);
            if (ready <= 0) {
                close(fd);
                free(net);
                if (ready == 0)
                    rex_error_set(err, REX_ERR_TIMEOUT, "socket connect timed out");
                return (ready == 0) ? REX_ERR_TIMEOUT : REX_ERR_IO;
            }
        }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error != 0) {
            close(fd);
            free(net);
            rex_error_set(err, REX_ERR_IO, "socket connect failed");
            return REX_ERR_IO;
        }
    }
    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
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
    int option = 1;
    int fd;
    socklen_t length = (socklen_t)sizeof(address);

    if (out == NULL || port_out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net listen");
        return REX_ERR_INVALID;
    }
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
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &option, sizeof(option));
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (host == NULL || host[0] == '\0') {
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        close(fd);
        free(net);
        rex_error_set(err, REX_ERR_INVALID, "listen host must be an IPv4 address");
        return REX_ERR_INVALID;
    }
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0
        || listen(fd, 4) != 0
        || getsockname(fd, (struct sockaddr *)&address, &length) != 0) {
        close(fd);
        free(net);
        rex_error_set(err, REX_ERR_IO, "socket bind or listen failed");
        return REX_ERR_IO;
    }
    net->fd = fd;
    *port_out = ntohs(address.sin_port);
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
    do {
        fd = accept(listener->fd, NULL, NULL);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        rex_error_set(err, REX_ERR_IO, "socket accept failed");
        return REX_ERR_IO;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    net = (rex_net *)calloc(1U, sizeof(*net));
    if (net == NULL) {
        close(fd);
        rex_error_set(err, REX_ERR_NOMEM, "net allocation failed");
        return REX_ERR_NOMEM;
    }
    net->fd = fd;
    *out = net;
    return REX_OK;
}

rex_result rex_net_set_nonblocking(rex_net *net, rex_error *err)
{
    int flags;

    if (net == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net socket");
        return REX_ERR_INVALID;
    }
    flags = fcntl(net->fd, F_GETFL, 0);
    if (flags < 0 || fcntl(net->fd, F_SETFL, flags | O_NONBLOCK) < 0) {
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
        written = send(net->fd, data, len, 0);
        if (written < 0 && errno == EINTR)
            continue;
        break;
    }
    if (written < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return REX_ERR_AGAIN;
        rex_error_set(err, REX_ERR_IO, "socket send failed");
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
        ssize_t written = send(net->fd, bytes + offset, len - offset, 0);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            rex_error_set(err, REX_ERR_IO, "socket send failed");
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
    ssize_t count;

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
    count = recv(net->fd, data, capacity, 0);
    if (count < 0) {
        if (errno == EINTR)
            return rex_net_recv(net, data, capacity, got, timeout_ms, err);
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return REX_ERR_TIMEOUT;
        rex_error_set(err, REX_ERR_IO, "socket recv failed");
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
