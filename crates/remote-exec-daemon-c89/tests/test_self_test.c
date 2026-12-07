#include <stdio.h>
#include <string.h>

#include "rex/rex_core.h"
#include "rex/rex_log.h"
#include "support/self_test_backend.h"

static int failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

static void run_self_test_case(
    self_test_case test_case,
    rex_result expected_result,
    rex_stop_reason expected_stop,
    const char *expected_message,
    unsigned expected_kills
)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_core core;
    rex_config config;
    rex_error error;
    rex_result result;
    const self_test_backend_view *view;

    self_test_backend_reset(test_case);
    rex_error_clear(&error);
    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    CHECK(rex_spawner_open(&spawner, &error) == REX_OK);
    if (loop == NULL || spawner == NULL)
        goto done;
    memset(&config, 0, sizeof(config));
    config.max_open_sessions = 1U;
    result = rex_core_init(&core, loop, spawner, &config, &error);
    CHECK(result == REX_OK);
    if (result != REX_OK)
        goto done;
    result = rex_core_self_test(&core, &error);
    view = self_test_backend_inspect();
    if (result != expected_result || core.stop_reason != expected_stop) {
        fprintf(
            stderr,
            "self-test case %u: result=%s stop=%s waits=%u message=%s\n",
            (unsigned)test_case,
            rex_result_name(result),
            rex_stop_reason_name(core.stop_reason),
            view->wait_calls,
            error.message
        );
    }
    CHECK(result == expected_result);
    CHECK(core.stop_reason == expected_stop);
    CHECK(view->proc_kill_calls == expected_kills);
    CHECK(
        view->proc_release_calls
        == (view->spawn_calls != 0U && test_case != SELF_TEST_SPAWN_FAILURE ? 1U : 0U)
    );
    CHECK(
        view->source_release_calls
        == (view->source_open_calls != 0U && test_case != SELF_TEST_SOURCE_OPEN_FAILURE ? 1U : 0U)
    );
    CHECK(view->live_handles == 2U); /* Only the caller's loop and spawner remain. */
    if (test_case == SELF_TEST_FAKE_BACKEND)
        CHECK(view->source_open_calls == 0U && view->spawn_calls == 0U);
    else
        CHECK(view->source_open_calls == 1U);
    if (view->spawn_calls != 0U)
        CHECK(view->spawn_request_valid);
    if (expected_result == REX_ERR_TIMEOUT) {
        CHECK(view->wait_calls != 0U);
        CHECK(view->elapsed_ms >= 10000U);
        CHECK(view->elapsed_ms < 10000U + (rex_u64)view->longest_wait_ms);
    }
    if (expected_message != NULL)
        CHECK(strcmp(error.message, expected_message) == 0);
    rex_core_shutdown(&core);

done:
    rex_spawner_close(spawner);
    rex_loop_close(loop);
    view = self_test_backend_inspect();
    CHECK(view->live_handles == 0U);
    CHECK(view->contract_errors == 0U);
}

int main(void)
{
    rex_log_set_level(REX_LOG_OFF);
    run_self_test_case(SELF_TEST_FAKE_BACKEND, REX_OK, REX_STOP_COMPLETED, NULL, 0U);
    run_self_test_case(
        SELF_TEST_SOURCE_OPEN_FAILURE,
        REX_ERR_IO,
        REX_STOP_ERROR,
        "injected self-test source failure",
        0U
    );
    run_self_test_case(
        SELF_TEST_SPAWN_FAILURE,
        REX_ERR_IO,
        REX_STOP_ERROR,
        "injected self-test spawn failure",
        0U
    );
    run_self_test_case(
        SELF_TEST_SOURCE_FAILURE,
        REX_ERR_IO,
        REX_STOP_ERROR,
        "self-test source reported an error",
        1U
    );
    run_self_test_case(
        SELF_TEST_WAIT_FAILURE,
        REX_ERR_IO,
        REX_STOP_ERROR,
        "self-test event wait failed",
        1U
    );
    run_self_test_case(
        SELF_TEST_MISSING_EOF,
        REX_ERR_TIMEOUT,
        REX_STOP_ERROR,
        "self-test timed out",
        1U
    );
    run_self_test_case(
        SELF_TEST_MISSING_EXIT,
        REX_ERR_TIMEOUT,
        REX_STOP_ERROR,
        "self-test timed out",
        1U
    );
    run_self_test_case(
        SELF_TEST_MISSING_MARKER,
        REX_ERR_INVALID,
        REX_STOP_ERROR,
        "self-test output marker missing",
        1U
    );
    run_self_test_case(
        SELF_TEST_NONZERO_EXIT,
        REX_ERR_INVALID,
        REX_STOP_ERROR,
        "self-test command failed",
        1U
    );
    run_self_test_case(SELF_TEST_SUCCESS, REX_OK, REX_STOP_COMPLETED, NULL, 0U);
    if (failures != 0) {
        fprintf(stderr, "%d self-test failure(s)\n", failures);
        return 1;
    }
    puts("self-test tests passed");
    return 0;
}
