#ifndef REX_NET_TEST_H
#define REX_NET_TEST_H

#include "rex/rex_types.h"

#if defined(REX_NET_TEST)
void rex_net_test_force_pending(int enabled);
void rex_net_test_force_timeout(int enabled);
/* Inject one interrupted send attempt; the next send uses the real socket. */
void rex_net_test_force_send_eintr(int enabled);
int rex_net_test_wait_timeout(rex_u32 timeout_ms);
#endif

#endif
