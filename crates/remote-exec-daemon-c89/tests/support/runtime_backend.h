#ifndef RUNTIME_TEST_BACKEND_H
#define RUNTIME_TEST_BACKEND_H

#include "rex/rex_runtime.h"
#include "rex/rex_net.h"
#include "rex/rex_buf.h"

/* Test-owned process and network objects implement the normal port APIs. */
typedef struct {
    rex_buf output;
    rex_buf input;
    rex_size send_allowance;
    rex_size send_chunk;
    unsigned send_calls;
    unsigned recv_calls;
    unsigned writable_calls;
    int eof;
    int closed;
} runtime_test_net;

typedef struct {
    rex_result spawn_result;
    unsigned kills;
    unsigned interrupts;
    unsigned retired;
    unsigned process_count;
    unsigned net_count;
    unsigned net_closes;
    rex_net *last_closed_net;
} runtime_test_state;

extern runtime_test_state runtime_test;
void runtime_test_begin(void);
void runtime_test_end(void);
void runtime_test_set_time(rex_time now);
void runtime_test_advance(rex_duration span);
rex_proc *runtime_test_proc(rex_source *source);
rex_net *runtime_test_net_open(void);
runtime_test_net *runtime_test_net_state(rex_net *net);
void runtime_test_net_feed(rex_net *net, const void *data, rex_size len);
void runtime_test_net_cleanup(void);

#endif
