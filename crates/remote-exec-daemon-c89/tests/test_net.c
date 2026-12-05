/*
 * Network timeout tests for the C89 daemon.
 *
 * The connect timeout is forced through the REX_NET_TEST hooks so the test
 * does not depend on a blackholed address or a full TCP backlog.  The real
 * select timeout is covered separately with an idle local listener.
 */

#include <stdio.h>
#include <time.h>

#include "rex/rex_net.h"
#include "rex/rex_net_test.h"

/* The net test links only the network backend, not a full port. */
int rex_stop_requested(void)
{
    return 0;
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
    result = rex_net_connect("127.0.0.1", 1U, 100U, &net, &err);
    finished = time(NULL);
    check(result == REX_ERR_TIMEOUT, "connect timeout result");
    check(net == NULL, "connect timeout output");
    check(finished - started < 3, "connect timeout duration");
    rex_net_test_force_pending(0);
    rex_net_test_force_timeout(0);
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
    result = rex_net_connect("127.0.0.1", port, 1000U, &client, &err);
    check(result == REX_OK, "connect success");
    if (client != NULL)
        rex_net_close(client);
    rex_net_close(listener);
}

int main(void)
{
    test_connect_timeout();
    test_wait_timeout();
    test_connect_success();
    if (failures != 0U) {
        printf("%u network check(s) failed\n", failures);
        return 1;
    }
    printf("network tests passed (%u checks)\n", checks);
    return 0;
}
