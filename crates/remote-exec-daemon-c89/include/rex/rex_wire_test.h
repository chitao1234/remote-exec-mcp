#ifndef REX_WIRE_TEST_H
#define REX_WIRE_TEST_H

#if defined(REX_PORT_TEST)
/* Reject arena requests, including those made by independently compiled codecs. */
void rex_arena_test_fail_alloc(int enabled);
#endif

#endif
