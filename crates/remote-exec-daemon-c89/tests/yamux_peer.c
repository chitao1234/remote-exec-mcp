#define _POSIX_C_SOURCE 200112L

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "rex/rex_envelope.h"
#include "rex/rex_yamux.h"
#include "rex/generated/messages.h"

static rex_result feed_yamux(rex_yamux *connection, const rex_u8 *data, rex_size len)
{
    while (len != 0U) {
        rex_u8 *dst = NULL;
        rex_size capacity = 0U;
        rex_result result = rex_yamux_input_reserve(connection, &dst, &capacity, NULL);

        if (result != REX_OK)
            return result;
        if (capacity > len)
            capacity = len;
        memcpy(dst, data, capacity);
        result = rex_yamux_input_commit(connection, capacity, NULL);
        if (result != REX_OK)
            return result;
        data += capacity;
        len -= capacity;
    }
    return REX_OK;
}

static int send_all(int fd, const void *data, size_t len)
{
    const unsigned char *bytes = (const unsigned char *)data;
    size_t offset = 0U;

    while (offset < len) {
        ssize_t written = send(fd, bytes + offset, len - offset, 0);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return 0;
        }
        if (written == 0)
            return 0;
        offset += (size_t)written;
    }
    return 1;
}

static int send_frames(rex_yamux *connection, int fd)
{
    rex_yamux_frame frame;

    while (rex_yamux_next_frame(connection, &frame)) {
        int ok = send_all(fd, frame.header, REX_YAMUX_HEADER_LEN)
                 && send_all(fd, frame.body, frame.body_len);
        rex_yamux_frame_release(&frame);
        if (!ok)
            return 0;
    }
    return 1;
}

static int connect_tcp(const char *address)
{
    char host[128];
    const char *colon;
    long port;
    struct sockaddr_in target;
    struct timeval timeout;
    int fd;

    colon = strrchr(address, ':');
    if (colon == NULL || (size_t)(colon - address) >= sizeof(host)) {
        fprintf(stderr, "invalid address: %s\n", address);
        return -1;
    }
    memcpy(host, address, (size_t)(colon - address));
    host[colon - address] = '\0';
    port = strtol(colon + 1, NULL, 10);
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "invalid port: %s\n", colon + 1);
        return -1;
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&target, 0, sizeof(target));
    target.sin_family = AF_INET;
    target.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &target.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    timeout.tv_sec = 15;
    timeout.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    if (connect(fd, (struct sockaddr *)&target, sizeof(target)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int listen_tcp(int port)
{
    struct sockaddr_in address;
    struct timeval timeout;
    int fd;
    int option = 1;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &option, sizeof(option));
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(fd, 1) != 0) {
        close(fd);
        return -1;
    }
    timeout.tv_sec = 15;
    timeout.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    return fd;
}

static int send_message(rex_yamux *connection, rex_u32 stream_id, const char *body, size_t len)
{
    rex_buf frame;
    rex_view view;
    rex_size accepted = 0U;
    int ok;

    rex_buf_init(&frame);
    view.data = (const rex_u8 *)body;
    view.len = len;
    ok = rex_envelope_encode(&frame, REX_MSG_RAW_DATA, view, NULL) == REX_OK;
    if (ok) {
        ok = rex_yamux_write_stream(connection, stream_id, frame.data, frame.len, &accepted, NULL)
                 == REX_OK
             && accepted == frame.len;
    }
    rex_buf_free(&frame);
    return ok;
}

static int drain_events(rex_yamux *connection, int fd, int server, int *received)
{
    rex_yamux_event event;

    while (rex_yamux_next_event(connection, &event)) {
        if (event.type == REX_YAMUX_EV_STREAM_DATA) {
            if (received != NULL && event.len >= 6U && event.data[0] == 6U
                && event.data[1] == (rex_u8)REX_MSG_RAW_DATA
                && memcmp(event.data + 2U, "world", 5U) == 0) {
                *received = 5;
            }
            rex_yamux_consume_stream(connection, event.stream_id, event.len, NULL);
        } else if (event.type == REX_YAMUX_EV_STREAM_OPENED && server) {
            if (!send_message(connection, event.stream_id, "world", 5U)
                || rex_yamux_finish_stream(connection, event.stream_id, NULL) != REX_OK) {
                rex_yamux_event_release(&event);
                return 0;
            }
        } else if (event.type == REX_YAMUX_EV_ERROR) {
            fprintf(stderr, "yamux error: %s\n", rex_yamux_last_error(connection));
            rex_yamux_event_release(&event);
            return 0;
        }
        rex_yamux_event_release(&event);
    }
    return send_frames(connection, fd);
}

static int run_client(const char *address)
{
    rex_yamux *connection;
    rex_u8 buffer[4096];
    rex_u32 stream_id = 0U;
    int fd;
    int received = 0;

    fd = connect_tcp(address);
    if (fd < 0) {
        fprintf(stderr, "connect failed: %s\n", address);
        return 1;
    }
    connection = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    if (connection == NULL) {
        close(fd);
        return 1;
    }
    if (rex_yamux_open_stream(connection, &stream_id, NULL) != REX_OK
        || !send_message(connection, stream_id, "hello", 5U)
        || rex_yamux_finish_stream(connection, stream_id, NULL) != REX_OK
        || !send_frames(connection, fd)) {
        fprintf(stderr, "client setup failed\n");
        rex_yamux_destroy(connection);
        close(fd);
        return 1;
    }
    while (received < 5) {
        ssize_t count = recv(fd, buffer, sizeof(buffer), 0);
        if (count <= 0) {
            fprintf(stderr, "client recv failed: %s\n", strerror(errno));
            rex_yamux_destroy(connection);
            close(fd);
            return 1;
        }
        if (feed_yamux(connection, buffer, (rex_size)count) != REX_OK
            || !drain_events(connection, fd, 0, &received)) {
            fprintf(stderr, "client yamux failed: %s\n", rex_yamux_last_error(connection));
            rex_yamux_destroy(connection);
            close(fd);
            return 1;
        }
    }
    printf("ok\n");
    rex_yamux_destroy(connection);
    close(fd);
    return 0;
}

static int run_server(int port)
{
    rex_yamux *connection;
    rex_u8 buffer[4096];
    int listener;
    int fd;

    listener = listen_tcp(port);
    if (listener < 0) {
        fprintf(stderr, "listen failed on port %d\n", port);
        return 1;
    }
    fd = accept(listener, NULL, NULL);
    close(listener);
    if (fd < 0) {
        fprintf(stderr, "accept failed\n");
        return 1;
    }
    connection = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, NULL);
    if (connection == NULL) {
        close(fd);
        return 1;
    }
    for (;;) {
        ssize_t count = recv(fd, buffer, sizeof(buffer), 0);
        if (count < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ECONNRESET)
                break;
            fprintf(stderr, "server recv failed: %s\n", strerror(errno));
            rex_yamux_destroy(connection);
            close(fd);
            return 1;
        }
        if (count == 0)
            break;
        if (feed_yamux(connection, buffer, (rex_size)count) != REX_OK
            || !drain_events(connection, fd, 1, NULL)) {
            fprintf(stderr, "server yamux failed: %s\n", rex_yamux_last_error(connection));
            rex_yamux_destroy(connection);
            close(fd);
            return 1;
        }
    }
    printf("ok\n");
    rex_yamux_destroy(connection);
    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc != 3) {
        fprintf(stderr, "usage: %s client <host:port> | server <port>\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "client") == 0)
        return run_client(argv[2]);
    if (strcmp(argv[1], "server") == 0) {
        long port = strtol(argv[2], NULL, 10);
        if (port <= 0 || port > 65535)
            return 2;
        return run_server((int)port);
    }
    fprintf(stderr, "unknown mode: %s\n", argv[1]);
    return 2;
}
