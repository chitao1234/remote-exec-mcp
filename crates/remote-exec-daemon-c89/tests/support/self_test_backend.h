#ifndef SELF_TEST_BACKEND_H
#define SELF_TEST_BACKEND_H

#include "rex/rex_types.h"

typedef enum {
    SELF_TEST_SUCCESS,
    SELF_TEST_FAKE_BACKEND,
    SELF_TEST_SOURCE_OPEN_FAILURE,
    SELF_TEST_SPAWN_FAILURE,
    SELF_TEST_SOURCE_FAILURE,
    SELF_TEST_WAIT_FAILURE,
    SELF_TEST_MISSING_EOF,
    SELF_TEST_MISSING_EXIT,
    SELF_TEST_MISSING_MARKER,
    SELF_TEST_NONZERO_EXIT
} self_test_case;

typedef struct {
    unsigned source_open_calls;
    unsigned source_release_calls;
    unsigned spawn_calls;
    unsigned proc_kill_calls;
    unsigned proc_release_calls;
    unsigned wait_calls;
    unsigned live_handles;
    unsigned contract_errors;
    int spawn_request_valid;
    rex_u64 elapsed_ms;
    rex_u32 longest_wait_ms;
} self_test_backend_view;

/* This backend supplies ordinary port/source symbols to the self-test target.
   It is never linked with the real source or native/fake port implementations. */
void self_test_backend_reset(self_test_case test_case);
const self_test_backend_view *self_test_backend_inspect(void);

#endif
