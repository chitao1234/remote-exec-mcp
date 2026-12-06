#ifndef REX_NET_TEST_H
#define REX_NET_TEST_H

#include "rex/rex_net.h"

#if defined(REX_NET_TEST)
void rex_net_test_force_socket_failure(int enabled);
void rex_net_test_force_setsockopt_failure(int enabled);
unsigned rex_net_test_setsockopt_failure_count(void);
void rex_net_test_force_pending(int enabled);
void rex_net_test_force_timeout(int enabled);
/* Inject the pending-connect SO_ERROR query outcome: query_failed selects
   the syscall-failure branch, otherwise so_error is returned by SO_ERROR. */
void rex_net_test_force_so_error(int query_failed, int so_error);
void rex_net_test_force_getsockname_failure(int enabled);
void rex_net_test_force_nonblocking_failure(int enabled);
void rex_net_test_force_listen_failure(int enabled);
int rex_net_test_set_send_buffer(rex_net *net, rex_u32 bytes);
int rex_net_test_set_receive_buffer(rex_net *net, rex_u32 bytes);
/* Inject one interrupted send attempt; the next send uses the real socket. */
void rex_net_test_force_send_eintr(int enabled);
int rex_net_test_wait_timeout(rex_u32 timeout_ms);
#endif

#endif
