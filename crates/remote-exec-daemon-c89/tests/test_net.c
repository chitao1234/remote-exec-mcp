/*
 * Network timeout tests for the C89 daemon.
 *
 * The connect timeout is forced through the REX_NET_TEST hooks so the test
 * does not depend on a blackholed address or a full TCP backlog.  The real
 * select timeout is covered separately with an idle local listener.
 */

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "rex/rex_net.h"
#include "rex/rex_net_test.h"
#include "rex/rex_platform.h"
#include "rex/rex_stop.h"
#include "rex/rex_time_raw.h"

#if defined(REX_PLATFORM_POSIX)
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#elif defined(REX_PLATFORM_OS2)
#define INCL_DOS
#include <os2.h>
#include <process.h>
#endif

static void reset_stop(void)
{
    rex_stop_reset();
}

static void request_stop(void)
{
    rex_stop_request();
}

static unsigned checks;
static unsigned failures;

static void check(int condition, const char *what)
{
    ++checks;
    if (!condition) {
        printf("FAIL %s\n", what);
        ++failures;
    }
}

static rex_result
connect_client(const char *host, rex_u16 port, rex_u32 timeout_ms, rex_net **out, rex_error *err)
{
    rex_net *net = NULL;
    rex_result result;
    rex_time deadline;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid net connect");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    result = rex_net_connect_begin(host, port, &net, err);
    if (result != REX_OK)
        return result;
    deadline = rex_time_add(rex_time_now(), rex_duration_ms(timeout_ms));
    for (;;) {
        rex_bool ready = REX_FALSE;
        rex_u32 remaining;

        result = rex_net_connect_finish(net, &ready, err);
        if (result != REX_OK) {
            rex_net_close(net);
            return result;
        }
        if (ready) {
            *out = net;
            return REX_OK;
        }
        remaining = rex_duration_timeout_ms(rex_time_remaining(rex_time_now(), deadline));
        if (remaining == 0U) {
            rex_net_close(net);
            rex_error_set(err, REX_ERR_TIMEOUT, "socket connect timed out");
            return REX_ERR_TIMEOUT;
        }
        result = rex_net_wait_writable(net, remaining, err);
        if (result != REX_OK) {
            rex_net_close(net);
            return result;
        }
    }
}

static void test_connect_timeout(void)
{
    rex_net *net = (rex_net *)1;
    rex_error err;
    rex_result result;
    time_t started;
    time_t finished;

    rex_error_clear(&err);
    rex_net_test_force_pending(1);
    rex_net_test_force_timeout(1);
    started = time(NULL);
    result = connect_client("127.0.0.1", 1U, 100U, &net, &err);
    finished = time(NULL);
    check(result == REX_ERR_TIMEOUT, "connect timeout result");
    check(net == NULL, "connect timeout output");
    check(finished - started < 3, "connect timeout duration");
    rex_net_test_force_pending(0);
    rex_net_test_force_timeout(0);
}

static void test_connect_so_error_failure(void)
{
    rex_net *net = (rex_net *)1;
    rex_error err;
    rex_result result;

    rex_net_test_force_pending(1);
    rex_net_test_force_timeout(0);

    rex_net_test_force_so_error(0, 111);
    result = connect_client("127.0.0.1", 1U, 100U, &net, &err);
    check(result == REX_ERR_IO, "connect reports SO_ERROR");
    check(net == NULL, "SO_ERROR output is null");

    net = (rex_net *)1;
    rex_net_test_force_so_error(1, 0);
    result = connect_client("127.0.0.1", 1U, 100U, &net, &err);
    check(result == REX_ERR_IO, "connect reports getsockopt SO_ERROR failure");
    check(net == NULL, "getsockopt SO_ERROR output is null");

    rex_net_test_force_so_error(0, 0);
    rex_net_test_force_pending(0);
}

static void test_socket_creation_failure(void)
{
    rex_net *net = (rex_net *)1;
    rex_u16 port = 0U;
    rex_error err;

    rex_error_clear(&err);
    rex_net_test_force_socket_failure(1);
    check(
        connect_client("127.0.0.1", 1U, 100U, &net, &err) == REX_ERR_IO,
        "socket creation failure reports connect I/O error"
    );
    check(net == NULL, "failed connect socket output is null");

    net = (rex_net *)1;
    rex_net_test_force_socket_failure(1);
    check(
        rex_net_listen("127.0.0.1", 0U, &net, &port, &err) == REX_ERR_IO,
        "socket creation failure reports listen I/O error"
    );
    check(net == NULL, "failed listen socket output is null");
    rex_net_test_force_socket_failure(0);
}

static void test_setsockopt_failure(void)
{
    rex_net *listener = NULL;
    rex_u16 port = 0U;
    rex_error err;
    unsigned failures_before = rex_net_test_setsockopt_failure_count();

    rex_error_clear(&err);
    rex_net_test_force_setsockopt_failure(1);
    check(
        rex_net_listen("127.0.0.1", 0U, &listener, &port, &err) == REX_OK,
        "listen continues after nonessential SO_REUSEADDR failure"
    );
    check(listener != NULL && port != 0U, "listen remains usable after SO_REUSEADDR failure");
    check(
        rex_net_test_setsockopt_failure_count() == failures_before + 1U,
        "SO_REUSEADDR failure injection reached setsockopt"
    );
    rex_net_test_force_setsockopt_failure(0);
    rex_net_close(listener);
}

static void test_wait_timeout(void)
{
    time_t started;
    time_t finished;

    started = time(NULL);
    check(rex_net_test_wait_timeout(100U) == 1, "wait timeout result");
    finished = time(NULL);
    check(finished - started < 3, "wait timeout duration");
}

static void test_connect_success(void)
{
    rex_net *listener = NULL;
    rex_net *client = NULL;
    rex_u16 port = 0U;
    rex_error err;
    rex_result result;

    rex_error_clear(&err);
    result = rex_net_listen("127.0.0.1", 0U, &listener, &port, &err);
    check(result == REX_OK, "listener create");
    if (result != REX_OK)
        return;
    result = connect_client("127.0.0.1", port, 1000U, &client, &err);
    check(result == REX_OK, "connect success");
    if (client != NULL)
        rex_net_close(client);
    rex_net_close(listener);
}

static int make_pair(rex_net **client_out, rex_net **server_out)
{
    rex_net *listener = NULL;
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_u16 port = 0U;
    rex_error err;

    rex_error_clear(&err);
    if (rex_net_listen("127.0.0.1", 0U, &listener, &port, &err) != REX_OK)
        return 0;
    if (connect_client("127.0.0.1", port, 1000U, &client, &err) != REX_OK) {
        rex_net_close(listener);
        return 0;
    }
    if (rex_net_accept(listener, 1000U, &server, &err) != REX_OK) {
        rex_net_close(client);
        rex_net_close(listener);
        return 0;
    }
    rex_net_close(listener);
    *client_out = client;
    *server_out = server;
    return 1;
}

static void test_accept_timeout(void)
{
    rex_net *listener = NULL;
    rex_net *client = NULL;
    rex_u16 port = 0U;
    rex_error err;
    rex_result result;

    rex_error_clear(&err);
    result = rex_net_listen("127.0.0.1", 0U, &listener, &port, &err);
    check(result == REX_OK, "accept timeout listener");
    if (result != REX_OK)
        return;
    result = rex_net_accept(listener, 100U, &client, &err);
    check(result == REX_ERR_TIMEOUT, "accept timeout result");
    check(client == NULL, "accept timeout output");
    rex_net_close(listener);
}

static void test_listen_bind_failure(void)
{
    rex_net *listener = NULL;
    rex_net *duplicate = NULL;
    rex_u16 port = 0U;
    rex_u16 duplicate_port = 0U;
    rex_error err;
    rex_result result;

    rex_error_clear(&err);
    result = rex_net_listen("127.0.0.1", 0U, &listener, &port, &err);
    check(result == REX_OK, "bind failure first listener");
    if (result != REX_OK)
        return;

    result = rex_net_listen("127.0.0.1", port, &duplicate, &duplicate_port, &err);
    check(result == REX_ERR_IO, "duplicate listen address reports I/O failure");
    check(duplicate == NULL, "duplicate listen failure leaves output null");
    rex_net_close(duplicate);
    rex_net_close(listener);
}

static void test_listen_failure(void)
{
    rex_net *listener = NULL;
    rex_u16 port = 0U;
    rex_error err;

    rex_error_clear(&err);
    rex_net_test_force_listen_failure(1);
    check(
        rex_net_listen("127.0.0.1", 0U, &listener, &port, &err) == REX_ERR_IO,
        "listen failure reports I/O error"
    );
    check(listener == NULL, "listen failure leaves listener output null");
    rex_net_test_force_listen_failure(0);
}

static void test_listen_getsockname_failure(void)
{
    rex_net *listener = NULL;
    rex_u16 port = 0U;
    rex_error err;
    rex_result result;

    rex_error_clear(&err);
    rex_net_test_force_getsockname_failure(1);
    result = rex_net_listen("127.0.0.1", 0U, &listener, &port, &err);
    check(result == REX_ERR_IO, "getsockname failure reports I/O error");
    check(listener == NULL, "getsockname failure leaves listener output null");
    rex_net_test_force_getsockname_failure(0);
}

static void test_listen_wildcard_host(void)
{
    rex_net *listener = NULL;
    rex_u16 port = 0U;
    rex_error err;

    rex_error_clear(&err);
    check(rex_net_listen(NULL, 0U, &listener, &port, &err) == REX_OK, "null listen host wildcard");
    check(listener != NULL && port != 0U, "null listen host bound ephemeral port");
    rex_net_close(listener);

    listener = NULL;
    port = 0U;
    rex_error_clear(&err);
    check(rex_net_listen("", 0U, &listener, &port, &err) == REX_OK, "empty listen host wildcard");
    check(listener != NULL && port != 0U, "empty listen host bound ephemeral port");
    rex_net_close(listener);
}

static void test_recv_timeout(void)
{
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_error err;
    rex_result result;
    rex_u8 byte = 0U;
    rex_size got = 0U;

    if (!make_pair(&client, &server))
        return;
    rex_error_clear(&err);
    result = rex_net_recv(server, &byte, 1U, &got, 100U, &err);
    check(result == REX_ERR_TIMEOUT, "recv timeout result");
    check(got == 0U, "recv timeout output");
    rex_net_close(client);
    rex_net_close(server);
}

static void test_send_receive(void)
{
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_error err;
    rex_result result;
    char data[4];
    rex_size got = 0U;
    rex_size sent = 0U;

    if (!make_pair(&client, &server))
        return;
    rex_error_clear(&err);
    result = rex_net_send_partial(client, "abc", 3U, &sent, &err);
    check(result == REX_OK && sent == 3U, "send payload");
    result = rex_net_recv(server, data, sizeof(data), &got, 1000U, &err);
    check(result == REX_OK, "recv after send");
    check(got == 3U && memcmp(data, "abc", 3U) == 0, "recv payload");
    rex_net_close(client);
    rex_net_close(server);
}

static void test_wait_writable(void)
{
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_error err;

    if (!make_pair(&client, &server))
        return;
    rex_error_clear(&err);
    check(rex_net_wait_writable(client, 1000U, &err) == REX_OK, "wait writable");
    rex_net_close(client);
    rex_net_close(server);
}

static void test_send_backpressure(int accepted_socket)
{
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_error err;
    rex_result result;
    unsigned char payload[32768];
    unsigned attempt;
    rex_size sent = 0U;
    rex_size total_sent = 0U;
    int reached_backpressure = 0;
    int timed_out_while_blocked = 0;

    memset(payload, 0x5AU, sizeof(payload));
    if (!make_pair(&client, &server))
        return;
    rex_error_clear(&err);
    if (accepted_socket) {
        rex_net *swap = client;

        client = server;
        server = swap;
    }
    check(rex_net_test_set_send_buffer(client, 4096U), "backpressure reduce send buffer");
    check(
        rex_net_test_set_receive_buffer(server, 4096U),
        "backpressure reduce peer receive buffer"
    );

    /* The peer deliberately does not read. Keep the amount bounded while
       filling the kernel send queue until the non-blocking API reports AGAIN. */
    for (attempt = 0U; attempt < 64U; ++attempt) {
        sent = 0U;
        result = rex_net_send_partial(client, payload, sizeof(payload), &sent, &err);
        if (result == REX_ERR_AGAIN) {
            reached_backpressure = 1;
            check(sent == 0U, "backpressure reports zero progress");
            result = rex_net_wait_writable(client, 50U, &err);
            if (result == REX_ERR_TIMEOUT) {
                timed_out_while_blocked = 1;
                break;
            }
            check(result == REX_OK, "backpressure wait writable result");
            if (result != REX_OK)
                break;
            continue;
        }
        check(result == REX_OK, "backpressure send result");
        if (result != REX_OK)
            break;
        check(sent > 0U && sent <= sizeof(payload), "partial send progress range");
        total_sent += sent;
    }
    check(total_sent > 0U, "backpressure sends data before full");
    check(reached_backpressure, "send queue reaches backpressure");
    check(timed_out_while_blocked, "wait writable times out under backpressure");
    request_stop();
    sent = 1U;
    result = rex_net_send_partial(client, payload, sizeof(payload), &sent, &err);
    check(result == REX_ERR_INTERRUPTED && sent == 0U, "stop during send backpressure");
    check(
        rex_net_wait_writable(client, 100U, &err) == REX_ERR_INTERRUPTED,
        "stop during writable backpressure"
    );
    reset_stop();
    rex_net_close(client);
    rex_net_close(server);
}

static void test_nonblocking_initialization_failures(void)
{
    rex_net *listener = (rex_net *)1;
    rex_net *client = (rex_net *)1;
    rex_net *server = (rex_net *)1;
    rex_u16 port = 0U;
    rex_error err;

    rex_error_clear(&err);
    rex_net_test_force_nonblocking_failure(1);
    check(
        rex_net_listen("127.0.0.1", 0U, &listener, &port, &err) == REX_ERR_IO,
        "listen rejects nonblocking initialization failure"
    );
    check(listener == NULL, "failed nonblocking listener output");
    rex_net_test_force_nonblocking_failure(0);
    if (rex_net_listen("127.0.0.1", 0U, &listener, &port, &err) != REX_OK) {
        check(0, "listener after nonblocking failure");
        return;
    }

    rex_net_test_force_nonblocking_failure(1);
    check(
        connect_client("127.0.0.1", port, 1000U, &client, &err) == REX_ERR_IO,
        "connect rejects nonblocking initialization failure"
    );
    check(client == NULL, "failed nonblocking connect output");
    rex_net_test_force_nonblocking_failure(0);
    if (connect_client("127.0.0.1", port, 1000U, &client, &err) != REX_OK) {
        check(0, "connect after nonblocking failure");
        rex_net_close(listener);
        return;
    }

    rex_net_test_force_nonblocking_failure(1);
    check(
        rex_net_accept(listener, 1000U, &server, &err) == REX_ERR_AGAIN,
        "accept discards connection after nonblocking initialization failure"
    );
    check(server == NULL, "failed nonblocking accept output");
    rex_net_test_force_nonblocking_failure(0);
    rex_net_close(client);
    client = NULL;
    check(
        connect_client("127.0.0.1", port, 1000U, &client, &err) == REX_OK,
        "reconnect after failed accept"
    );
    if (client != NULL) {
        check(
            rex_net_accept(listener, 1000U, &server, &err) == REX_OK,
            "accept after nonblocking failure"
        );
        rex_net_close(server);
    }
    rex_net_close(client);
    rex_net_close(listener);
}

static void test_send_zero_length(void)
{
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_error err;
    rex_size sent = 1U;

    if (!make_pair(&client, &server))
        return;
    rex_error_clear(&err);
    check(
        rex_net_send_partial(client, NULL, 0U, &sent, &err) == REX_OK,
        "zero-length partial send accepts null data"
    );
    check(sent == 0U, "zero-length partial send reports no progress");
    sent = 1U;
    check(
        rex_net_send_partial(client, NULL, 1U, &sent, &err) == REX_ERR_INVALID,
        "partial send rejects null data with nonzero length"
    );
    check(sent == 0U, "invalid partial send resets progress");
    {
        rex_u8 byte = 0U;
        rex_size got = 1U;

        check(
            rex_net_recv(server, NULL, 1U, &got, 10U, &err) == REX_ERR_INVALID,
            "recv rejects null data"
        );
        check(got == 0U, "invalid recv resets byte count");
        check(
            rex_net_recv(server, &byte, 1U, NULL, 10U, &err) == REX_ERR_INVALID,
            "recv rejects null byte-count output"
        );
    }
    rex_net_close(client);
    rex_net_close(server);
}

static void test_stop_before_send(void)
{
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_error err;
    rex_result result;
    rex_size sent = 0U;

    if (!make_pair(&client, &server))
        return;
    rex_error_clear(&err);
    reset_stop();
    request_stop();
    result = rex_net_send_partial(client, "x", 1U, &sent, &err);
    check(result == REX_ERR_INTERRUPTED, "stop before send_partial");
    check(sent == 0U, "stop before send_partial output");
    reset_stop();
    rex_net_close(client);
    rex_net_close(server);
}

static void test_recv_closed(void)
{
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_error err;
    rex_result result;
    rex_u8 byte = 0U;
    rex_size got = 1U;

    if (!make_pair(&client, &server))
        return;
    rex_net_close(client);
    rex_error_clear(&err);
    result = rex_net_recv(server, &byte, 1U, &got, 1000U, &err);
    check(result == REX_OK, "recv closed result");
    check(got == 0U, "recv closed output");
    rex_net_close(server);
}

static void test_invalid_host(void)
{
    rex_net *net = NULL;
    rex_u16 port = 0U;
    rex_error err;

    rex_error_clear(&err);
    check(
        rex_net_listen("not-an-ip", 0U, &net, &port, &err) == REX_ERR_INVALID,
        "invalid listen host"
    );
    check(
        connect_client("not-an-ip", 1U, 10U, &net, &err) == REX_ERR_INVALID,
        "invalid connect host"
    );
}

static void test_close_null(void)
{
    rex_net_close(NULL);
}

static void test_invalid_arguments(void)
{
    rex_net *net = (rex_net *)1;
    rex_error err;
    rex_u8 byte = 0U;
    rex_size got = 0U;
    rex_size sent = 1U;
    rex_u16 port = 0U;

    rex_error_clear(&err);
    check(connect_client(NULL, 1U, 10U, &net, &err) == REX_ERR_INVALID, "null connect host");
    check(
        connect_client("127.0.0.1", 1U, 10U, NULL, &err) == REX_ERR_INVALID,
        "null connect output"
    );
    check(rex_net_accept(NULL, 10U, &net, &err) == REX_ERR_INVALID, "null accept listener");
    check(rex_net_accept(NULL, 10U, NULL, &err) == REX_ERR_INVALID, "null accept output");
    check(
        rex_net_listen("127.0.0.1", 0U, NULL, &port, &err) == REX_ERR_INVALID,
        "null listen output"
    );
    check(
        rex_net_listen("127.0.0.1", 0U, &net, NULL, &err) == REX_ERR_INVALID,
        "null listen port output"
    );
    got = 1U;
    check(
        rex_net_recv(NULL, &byte, 1U, &got, 10U, &err) == REX_ERR_INVALID,
        "null recv connection"
    );
    check(got == 0U, "null recv output");
    sent = 1U;
    check(
        rex_net_send_partial(NULL, "x", 1U, &sent, &err) == REX_ERR_INVALID,
        "null partial-send connection"
    );
    check(sent == 0U, "null partial-send output reset");
    check(
        rex_net_send_partial(NULL, NULL, 0U, &sent, &err) == REX_ERR_INVALID,
        "null partial-send connection wins over zero length"
    );
    check(rex_net_send_partial(NULL, "x", 1U, NULL, &err) == REX_ERR_INVALID, "null sent output");
    check(rex_net_wait_writable(NULL, 10U, &err) == REX_ERR_INVALID, "null writable connection");
}

static void test_stop_before_calls(void)
{
    rex_net *listener = NULL;
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_u16 port = 0U;
    rex_error err;
    rex_result result;
    rex_u8 byte = 0U;
    rex_size got = 0U;

    rex_error_clear(&err);
    reset_stop();
    rex_net_test_force_pending(1);
    request_stop();
    result = connect_client("127.0.0.1", 1U, 100U, &client, &err);
    check(result == REX_ERR_INTERRUPTED, "stop before connect");
    check(client == NULL, "stop before connect output");
    rex_net_test_force_pending(0);

    reset_stop();
    rex_error_clear(&err);
    result = rex_net_listen("127.0.0.1", 0U, &listener, &port, &err);
    if (result != REX_OK)
        fprintf(stderr, "stop listener creation error: %s\n", err.message);
    check(result == REX_OK, "stop listener create");
    if (result == REX_OK) {
        request_stop();
        result = rex_net_accept(listener, 100U, &server, &err);
        check(result == REX_ERR_INTERRUPTED, "stop before accept");
        reset_stop();
        rex_net_close(listener);
    }

    reset_stop();
    if (!make_pair(&client, &server))
        return;
    request_stop();
    result = rex_net_recv(server, &byte, 1U, &got, 100U, &err);
    check(result == REX_ERR_INTERRUPTED, "stop before recv");
    result = rex_net_wait_writable(client, 100U, &err);
    check(result == REX_ERR_INTERRUPTED, "stop before wait_writable");
    reset_stop();
    rex_net_close(client);
    rex_net_close(server);
}

static void test_send_eintr_retry(void)
{
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_error err;
    rex_result result;
    rex_size sent = 0U;
    rex_u8 received[1];
    rex_size got;

    if (!make_pair(&client, &server))
        return;
    reset_stop();
    rex_net_test_force_send_eintr(1);
    result = rex_net_send_partial(client, "x", 1U, &sent, &err);
    check(result == REX_OK, "send_partial retries EINTR");
    check(sent == 1U, "send_partial reports progress after EINTR");
    result = rex_net_recv(server, received, 1U, &got, 1000U, &err);
    check(result == REX_OK && got == 1U && received[0] == 'x', "send_partial payload after EINTR");
    rex_net_test_force_send_eintr(0);
    rex_net_close(client);
    rex_net_close(server);
}

#if defined(REX_PLATFORM_POSIX)
static volatile sig_atomic_t alarm_count;

static void alarm_handler(int signal_number)
{
    (void)signal_number;
    ++alarm_count;
    rex_stop_request();
}

static void start_alarm(unsigned milliseconds)
{
    struct itimerval timer;

    memset(&timer, 0, sizeof(timer));
    timer.it_value.tv_sec = (long)(milliseconds / 1000U);
    timer.it_value.tv_usec = (long)((milliseconds % 1000U) * 1000U);
    (void)setitimer(ITIMER_REAL, &timer, NULL);
}

static void stop_alarm(void)
{
    struct itimerval timer;

    memset(&timer, 0, sizeof(timer));
    (void)setitimer(ITIMER_REAL, &timer, NULL);
}

static long elapsed_ms(const struct timeval *start, const struct timeval *end)
{
    return (long)(end->tv_sec - start->tv_sec) * 1000L
           + (long)(end->tv_usec - start->tv_usec) / 1000L;
}

static void test_connect_eintr_stop(void)
{
    int pending_clients[32];
    unsigned pending_count = 0U;
    int listener_fd = -1;
    int fd;
    int flags;
    unsigned index;
    int saw_pending = 0;
    struct sockaddr_in address;
    socklen_t address_len = (socklen_t)sizeof(address);
    rex_net *net = NULL;
    rex_error err;
    rex_result result;
    struct timeval start;
    struct timeval end;

    memset(pending_clients, 0xFF, sizeof(pending_clients));
    memset(&address, 0, sizeof(address));
    listener_fd = socket(AF_INET, SOCK_STREAM, 0);
    check(listener_fd >= 0, "connect EINTR listener socket");
    if (listener_fd < 0)
        goto cleanup;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0U;
    if (bind(listener_fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        check(0, "connect EINTR listener bind");
        goto cleanup;
    }
    check(1, "connect EINTR listener bind");
    if (getsockname(listener_fd, (struct sockaddr *)&address, &address_len) != 0) {
        check(0, "connect EINTR listener address");
        goto cleanup;
    }
    if (listen(listener_fd, 1) != 0) {
        check(0, "connect EINTR listener listen");
        goto cleanup;
    }

    /* Leave the accept queue full so the client connect must wait for a
       non-blocking connection that cannot complete until the listener drains. */
    for (index = 0U; index < sizeof(pending_clients) / sizeof(pending_clients[0]); ++index) {
        struct timeval poll_timeout;
        fd_set writable;
        int poll_result;

        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            continue;
        flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            (void)close(fd);
            continue;
        }
        result =
            connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0 ? REX_OK : REX_ERR_IO;
        if (result != REX_OK && errno != EINPROGRESS && errno != EALREADY && errno != EWOULDBLOCK) {
            (void)close(fd);
            continue;
        }
        pending_clients[pending_count++] = fd;
        FD_ZERO(&writable);
        FD_SET(fd, &writable);
        poll_timeout.tv_sec = 0L;
        poll_timeout.tv_usec = 0L;
        poll_result = select(fd + 1, NULL, &writable, NULL, &poll_timeout);
        if (poll_result == 0)
            saw_pending = 1;
    }
    check(saw_pending, "connect EINTR fills local accept queue");
    if (!saw_pending)
        goto cleanup;

    reset_stop();
    alarm_count = 0;
    rex_error_clear(&err);
    gettimeofday(&start, NULL);
    start_alarm(100U);
    result = connect_client("127.0.0.1", ntohs(address.sin_port), 5000U, &net, &err);
    stop_alarm();
    gettimeofday(&end, NULL);
    check(result == REX_ERR_INTERRUPTED, "connect select EINTR observes stop");
    check(net == NULL, "connect EINTR output is null");
    check(alarm_count != 0, "connect EINTR delivered asynchronous signal");
    check(elapsed_ms(&start, &end) >= 50L, "connect waited for asynchronous signal");
    check(elapsed_ms(&start, &end) < 1000L, "connect EINTR prompt");

cleanup:
    stop_alarm();
    reset_stop();
    rex_net_close(net);
    for (index = 0U; index < pending_count; ++index)
        (void)close(pending_clients[index]);
    if (listener_fd >= 0)
        (void)close(listener_fd);
}

static void test_wait_writable_eintr_stop(void)
{
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_error err;
    rex_result result;
    unsigned char payload[32768];
    unsigned attempt;
    rex_size sent;
    int reached_backpressure = 0;
    struct timeval start;
    struct timeval end;

    memset(payload, 0x5AU, sizeof(payload));
    if (!make_pair(&client, &server))
        return;
    rex_error_clear(&err);
    check(rex_net_test_set_send_buffer(client, 4096U), "writable EINTR reduce send buffer");
    check(
        rex_net_test_set_receive_buffer(server, 4096U),
        "writable EINTR reduce peer receive buffer"
    );
    for (attempt = 0U; attempt < 64U; ++attempt) {
        sent = 0U;
        result = rex_net_send_partial(client, payload, sizeof(payload), &sent, &err);
        if (result == REX_ERR_AGAIN) {
            reached_backpressure = 1;
            break;
        }
        if (result != REX_OK)
            break;
    }
    check(reached_backpressure, "writable EINTR reaches send backpressure");
    if (reached_backpressure) {
        reset_stop();
        alarm_count = 0;
        rex_error_clear(&err);
        gettimeofday(&start, NULL);
        start_alarm(100U);
        result = rex_net_wait_writable(client, 5000U, &err);
        stop_alarm();
        gettimeofday(&end, NULL);
        check(result == REX_ERR_INTERRUPTED, "wait_writable select EINTR observes stop");
        check(alarm_count != 0, "wait_writable delivered asynchronous signal");
        check(elapsed_ms(&start, &end) >= 50L, "wait_writable waited for asynchronous signal");
        check(elapsed_ms(&start, &end) < 1000L, "wait_writable EINTR prompt");
    }
    stop_alarm();
    reset_stop();
    rex_net_close(client);
    rex_net_close(server);
}

static void test_eintr_stop(void)
{
    struct sigaction action;
    rex_net *listener = NULL;
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_u16 port = 0U;
    rex_error err;
    rex_result result;
    rex_u8 byte = 0U;
    rex_size got = 0U;
    struct timeval start;
    struct timeval end;

    memset(&action, 0, sizeof(action));
    action.sa_handler = alarm_handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    check(sigaction(SIGALRM, &action, NULL) == 0, "install SIGALRM");
    test_connect_eintr_stop();
    test_wait_writable_eintr_stop();
    reset_stop();
    rex_error_clear(&err);

    result = rex_net_listen("127.0.0.1", 0U, &listener, &port, &err);
    check(result == REX_OK, "eintr listener");
    if (result != REX_OK)
        return;
    gettimeofday(&start, NULL);
    start_alarm(10U);
    result = rex_net_accept(listener, 5000U, &client, &err);
    stop_alarm();
    gettimeofday(&end, NULL);
    check(result == REX_ERR_INTERRUPTED, "accept EINTR stop");
    check(elapsed_ms(&start, &end) < 1000L, "accept EINTR prompt");
    reset_stop();
    rex_net_close(listener);

    if (!make_pair(&client, &server))
        return;
    reset_stop();
    gettimeofday(&start, NULL);
    start_alarm(10U);
    result = rex_net_recv(server, &byte, 1U, &got, 5000U, &err);
    stop_alarm();
    gettimeofday(&end, NULL);
    check(result == REX_ERR_INTERRUPTED, "recv EINTR stop");
    check(elapsed_ms(&start, &end) < 1000L, "recv EINTR prompt");
    reset_stop();
    rex_net_close(client);
    rex_net_close(server);
}
#endif

#if defined(REX_PLATFORM_OS2)
static void os2_stop_thread(void *argument)
{
    REX_UNUSED(argument);
    DosSleep(50U);
    rex_stop_request();
    _endthread();
}

static void test_os2_blocking_stop(void)
{
    rex_net *listener = NULL;
    rex_net *client = NULL;
    rex_net *server = NULL;
    rex_u16 port = 0U;
    rex_error err;
    rex_result result;
    rex_u8 byte = 0U;
    rex_size got = 0U;
    time_t started;
    time_t finished;
    int tid;

    reset_stop();
    rex_error_clear(&err);
    if (rex_net_listen("127.0.0.1", 0U, &listener, &port, &err) != REX_OK)
        return;
    tid = _beginthread(os2_stop_thread, NULL, 64U * 1024U, NULL);
    check(tid != -1, "os2 stop thread");
    started = time(NULL);
    result = rex_net_accept(listener, 5000U, &client, &err);
    finished = time(NULL);
    check(result == REX_ERR_INTERRUPTED, "os2 accept interrupted");
    check(client == NULL, "os2 accept output");
    check(finished - started < 3, "os2 accept prompt");
    rex_net_close(listener);
    if (client != NULL)
        rex_net_close(client);

    reset_stop();
    if (!make_pair(&client, &server))
        return;
    reset_stop();
    tid = _beginthread(os2_stop_thread, NULL, 64U * 1024U, NULL);
    check(tid != -1, "os2 stop thread recv");
    started = time(NULL);
    result = rex_net_recv(server, &byte, 1U, &got, 5000U, &err);
    finished = time(NULL);
    check(result == REX_ERR_INTERRUPTED, "os2 recv interrupted");
    check(finished - started < 3, "os2 recv prompt");
    reset_stop();
    rex_net_close(client);
    rex_net_close(server);
}
#endif

int main(void)
{
    test_connect_timeout();
    test_connect_so_error_failure();
    test_socket_creation_failure();
    test_setsockopt_failure();
    test_wait_timeout();
    test_connect_success();
    test_listen_bind_failure();
    test_listen_failure();
    test_listen_getsockname_failure();
    test_listen_wildcard_host();
    test_accept_timeout();
    test_recv_timeout();
    test_send_receive();
    test_wait_writable();
    test_send_backpressure(0);
    test_send_backpressure(1);
    test_nonblocking_initialization_failures();
    test_send_zero_length();
    test_stop_before_send();
    test_recv_closed();
    test_invalid_host();
    test_close_null();
    test_invalid_arguments();
    test_stop_before_calls();
    test_send_eintr_retry();
#if defined(REX_PLATFORM_POSIX)
    test_eintr_stop();
#elif defined(REX_PLATFORM_OS2)
    test_os2_blocking_stop();
#endif
    if (failures != 0U) {
        printf("%u network check(s) failed\n", failures);
        return 1;
    }
    printf("network tests passed (%u checks)\n", checks);
    return 0;
}
