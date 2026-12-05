/*
 * OS/2 port tests: stop flags, loop owner guard, spawner owner guard,
 * startup failures, and a real signal interrupting a blocking loop wait.
 *
 * This suite links the real port_os2.c, not the fake backend.
 */

#include <signal.h>
#include <stdio.h>
#include <string.h>

#define INCL_DOS
#define INCL_DOSERRORS
#define INCL_DOSEXCEPTIONS
#include <os2.h>
#include <bsexcpt.h>
#include <process.h>

#include "rex/rex_block.h"
#include "rex/rex_config.h"
#include "rex/rex_core.h"
#include "rex/rex_loop.h"
#include "rex/rex_platform.h"
#include "rex/rex_source.h"
#include "rex/rex_spawn.h"

static int failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

typedef struct {
    rex_loop *loop;
    rex_loop *spawn_loop;
    rex_spawner *spawner;
    rex_block_pool *blocks;
    rex_source *source;
    rex_result result;
} thread_probe;

static void loop_owner_thread(void *argument)
{
    thread_probe *probe = (thread_probe *)argument;
    rex_event event;
    rex_bool has_event = REX_FALSE;

    memset(&event, 0, sizeof(event));
    probe->result = rex_loop_poll_event(probe->loop, &event, &has_event);
    _endthread();
}

static void spawn_owner_thread(void *argument)
{
    thread_probe *probe = (thread_probe *)argument;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_error err;

    memset(&request, 0, sizeof(request));
    request.command = "exit 0";
    request.shell = "cmd.exe";
    request.source = probe->source;
    rex_error_clear(&err);
    probe->result = rex_spawn(probe->spawner, probe->blocks, &request, 0U, &proc, &err);
    if (proc != NULL)
        rex_proc_release(proc);
    _endthread();
}

static void async_stop_thread(void *argument)
{
    REX_UNUSED(argument);
    DosSleep(50U);
    rex_stop_request();
    _endthread();
}

static void async_signal_thread(void *argument)
{
    PTIB tib;
    PPIB pib;
    PID pid = 0U;

    REX_UNUSED(argument);
    if (DosGetInfoBlocks(&tib, &pib) == NO_ERROR)
        pid = pib->pib_ulpid;
    DosSleep(50U);
    (void)DosSendSignalException(pid, XCPT_SIGNAL_BREAK);
    _endthread();
}

static ULONG APIENTRY signal_exception_handler(
    PEXCEPTIONREPORTRECORD report,
    PEXCEPTIONREGISTRATIONRECORD registration,
    PCONTEXTRECORD context,
    PVOID reserved
)
{
    REX_UNUSED(registration);
    REX_UNUSED(context);
    REX_UNUSED(reserved);
    if (report->ExceptionNum == XCPT_SIGNAL
        && (report->ExceptionInfo[0] == XCPT_SIGNAL_INTR
            || report->ExceptionInfo[0] == XCPT_SIGNAL_BREAK)) {
        rex_stop_request();
        return XCPT_CONTINUE_EXECUTION;
    }
    return XCPT_CONTINUE_SEARCH;
}

static int join_thread(TID tid)
{
    APIRET rc;

    do {
        rc = DosWaitThread(&tid, DCWW_WAIT);
    } while (rc == ERROR_INTERRUPT);
    return rc == NO_ERROR || rc == ERROR_INVALID_THREADID;
}

static void test_stop_api(void)
{
    rex_error err;

    rex_error_clear(&err);
    CHECK(rex_stop_install(&err) == REX_OK);
    CHECK(!rex_stop_requested());
    CHECK(raise(SIGTERM) == 0);
    CHECK(rex_stop_requested());
    rex_stop_reset();
    CHECK(!rex_stop_requested());
    CHECK(raise(SIGINT) == 0);
    CHECK(rex_stop_requested());
    rex_stop_reset();
    rex_stop_request();
    CHECK(rex_stop_requested());
    rex_stop_reset();
    CHECK(!rex_stop_requested());
}

static void test_loop_timeout(void)
{
    rex_loop *loop = NULL;
    rex_event event;
    rex_bool has_event = REX_TRUE;
    rex_error err;

    rex_error_clear(&err);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    CHECK(loop != NULL);
    memset(&event, 0, sizeof(event));
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK);
    CHECK(!has_event);
    CHECK(rex_loop_wait_event(loop, &event, 50U, &has_event) == REX_OK);
    CHECK(!has_event);
    rex_loop_wake(loop);
    CHECK(rex_loop_wait_event(loop, &event, 100U, &has_event) == REX_OK);
    CHECK(!has_event);
    rex_loop_close(loop);
    rex_loop_close(NULL);
    rex_loop_wake(NULL);
}

static void test_loop_owner_guard(void)
{
    rex_loop *loop = NULL;
    thread_probe probe;
    rex_error err;
    TID tid;

    rex_error_clear(&err);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    memset(&probe, 0, sizeof(probe));
    probe.loop = loop;
    probe.result = REX_OK;
    tid = (TID)_beginthread(loop_owner_thread, NULL, 64U * 1024U, &probe);
    CHECK(tid != (TID)-1);
    if (tid != (TID)-1)
        CHECK(join_thread(tid));
    CHECK(probe.result == REX_ERR_INVALID);
    rex_loop_close(loop);
}

static void test_spawn_owner_guard(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool blocks;
    rex_source *source = NULL;
    thread_probe probe;
    rex_error err;
    TID tid;

    rex_error_clear(&err);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    CHECK(rex_spawner_open(&spawner, &err) == REX_OK);
    CHECK(rex_block_pool_init(&blocks, 4096U, 4U, &err) == REX_OK);
    CHECK(rex_source_open(&source, loop, 0U, 4096U, &err) == REX_OK);
    memset(&probe, 0, sizeof(probe));
    probe.spawner = spawner;
    probe.blocks = &blocks;
    probe.source = source;
    probe.result = REX_OK;
    tid = (TID)_beginthread(spawn_owner_thread, NULL, 64U * 1024U, &probe);
    CHECK(tid != (TID)-1);
    if (tid != (TID)-1)
        CHECK(join_thread(tid));
    CHECK(probe.result == REX_ERR_INVALID);
    rex_source_release(source);
    rex_spawner_close(spawner);
    rex_block_pool_free(&blocks);
    rex_loop_close(loop);
}

static void run_spawn_failure(int api)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool blocks;
    rex_source *source = NULL;
    rex_spawn_req request;
    rex_proc *proc = (rex_proc *)1;
    rex_error err;

    rex_error_clear(&err);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    CHECK(rex_spawner_open(&spawner, &err) == REX_OK);
    CHECK(rex_block_pool_init(&blocks, 4096U, 4U, &err) == REX_OK);
    CHECK(rex_source_open(&source, loop, 0U, 4096U, &err) == REX_OK);
    memset(&request, 0, sizeof(request));
    request.shell = "cmd.exe";
    request.command = "exit 0";
    request.workdir = ".";
    request.spawn_timeout_ms = 1000U;
    request.source = source;
    rex_os2_test_fail_api(api);
    CHECK(rex_spawn(spawner, &blocks, &request, 0U, &proc, &err) == REX_ERR_IO);
    rex_os2_test_fail_api(REX_OS2_TEST_FAIL_NONE);
    CHECK(proc == NULL);
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(source);
    rex_spawner_close(spawner);
    rex_block_pool_free(&blocks);
    rex_loop_close(loop);
}

static void test_spawn_api_failures(void)
{
    run_spawn_failure(REX_OS2_TEST_FAIL_EXEC_PGM);
    run_spawn_failure(REX_OS2_TEST_FAIL_CREATE_PIPE);
    run_spawn_failure(REX_OS2_TEST_FAIL_WRITE);
    run_spawn_failure(REX_OS2_TEST_FAIL_THREAD);
}

static void test_spawn_watchdog_failure(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool blocks;
    rex_source *source = NULL;
    rex_spawn_req request;
    rex_proc *proc = (rex_proc *)1;
    rex_error err;

    rex_error_clear(&err);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    CHECK(rex_spawner_open(&spawner, &err) == REX_OK);
    CHECK(rex_block_pool_init(&blocks, 4096U, 4U, &err) == REX_OK);
    CHECK(rex_source_open(&source, loop, 0U, 4096U, &err) == REX_OK);
    memset(&request, 0, sizeof(request));
    request.shell = "cmd.exe";
    request.command = "exit 0";
    request.workdir = ".";
    request.spawn_timeout_ms = 1000U;
    request.source = source;
    rex_spawn_test_fail_watchdog(1);
    rex_os2_test_fail_api(REX_OS2_TEST_FAIL_WAIT_CHILD);
    CHECK(rex_spawn(spawner, &blocks, &request, 0U, &proc, &err) == REX_ERR_IO);
    rex_spawn_test_fail_watchdog(0);
    rex_os2_test_fail_api(REX_OS2_TEST_FAIL_NONE);
    CHECK(proc == NULL);
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(source);
    rex_spawner_close(spawner);
    rex_block_pool_free(&blocks);
    rex_loop_close(loop);
}

static void test_open_failures(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_error err;

    rex_error_clear(&err);
    rex_os2_test_fail_loop_event(1);
    CHECK(rex_loop_open(&loop, &err) == REX_ERR_IO);
    rex_os2_test_fail_loop_event(0);
    CHECK(loop == NULL);

    rex_os2_test_fail_spawner_mutex(1);
    CHECK(rex_spawner_open(&spawner, &err) == REX_ERR_IO);
    rex_os2_test_fail_spawner_mutex(0);
    CHECK(spawner == NULL);

    CHECK(rex_spawner_open(&spawner, &err) == REX_OK);
    CHECK(spawner != NULL);
    rex_spawner_close(spawner);
    rex_spawner_close(NULL);
}

static void test_async_stop(void)
{
    rex_loop *loop = NULL;
    rex_event event;
    rex_bool has_event = REX_FALSE;
    rex_error err;
    rex_result result;
    TID tid;

    rex_error_clear(&err);
    rex_stop_reset();
    CHECK(rex_stop_install(&err) == REX_OK);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    memset(&event, 0, sizeof(event));
    tid = (TID)_beginthread(async_stop_thread, NULL, 64U * 1024U, NULL);
    CHECK(tid != (TID)-1);
    result = rex_loop_wait_event(loop, &event, 5000U, &has_event);
    CHECK(result == REX_ERR_INTERRUPTED);
    CHECK(rex_stop_requested());
    if (tid != (TID)-1)
        CHECK(join_thread(tid));
    rex_stop_reset();
    rex_loop_close(loop);
}

static void test_self_test_failure(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_core core;
    rex_config config;
    rex_error err;

    rex_error_clear(&err);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    CHECK(rex_spawner_open(&spawner, &err) == REX_OK);
    rex_config_defaults(&config);
    CHECK(rex_core_init(&core, loop, spawner, &config, &err) == REX_OK);
    rex_core_test_self_test_command(NULL);
    CHECK(rex_core_self_test(&core, &err) == REX_OK);
    CHECK(core.stop_reason == REX_STOP_COMPLETED);

    rex_os2_test_fail_api(REX_OS2_TEST_FAIL_EXEC_PGM);
    CHECK(rex_core_self_test(&core, &err) != REX_OK);
    rex_os2_test_fail_api(REX_OS2_TEST_FAIL_NONE);
    CHECK(core.stop_reason == REX_STOP_ERROR);

    rex_core_test_self_test_command("exit 7");
    CHECK(rex_core_self_test(&core, &err) != REX_OK);
    CHECK(core.stop_reason == REX_STOP_ERROR);

    rex_core_test_self_test_command("echo no-marker");
    CHECK(rex_core_self_test(&core, &err) != REX_OK);
    CHECK(core.stop_reason == REX_STOP_ERROR);

    rex_core_test_self_test_command("exit 0");
    CHECK(rex_core_self_test(&core, &err) != REX_OK);
    CHECK(core.stop_reason == REX_STOP_ERROR);
    rex_core_test_self_test_command(NULL);
    rex_core_shutdown(&core);
    rex_spawner_close(spawner);
    rex_loop_close(loop);
}

static void test_async_signal_stop(void)
{
    rex_loop *loop = NULL;
    rex_event event;
    rex_bool has_event = REX_FALSE;
    rex_error err;
    rex_result result;
    TID tid;
    ULONG times = 0U;
    EXCEPTIONREGISTRATIONRECORD registration;
    PTIB tib;
    PPIB pib;
    PID pid = 0U;
    APIRET rc;

    rex_error_clear(&err);
    rex_stop_reset();
    CHECK(rex_stop_install(&err) == REX_OK);
    memset(&registration, 0, sizeof(registration));
    registration.ExceptionHandler = (ERR)signal_exception_handler;
    CHECK(DosSetExceptionHandler(&registration) == NO_ERROR);
    CHECK(DosSetSignalExceptionFocus(TRUE, &times) == NO_ERROR);
    if (DosGetInfoBlocks(&tib, &pib) != NO_ERROR) {
        (void)DosSetSignalExceptionFocus(FALSE, &times);
        (void)DosUnsetExceptionHandler(&registration);
        return;
    }
    pid = pib->pib_ulpid;
    rc = DosSendSignalException(pid, XCPT_SIGNAL_BREAK);
    if (rc != NO_ERROR) {
        printf("SKIP async signal exception delivery (rc=%lu)\n", (unsigned long)rc);
        (void)DosSetSignalExceptionFocus(FALSE, &times);
        (void)DosUnsetExceptionHandler(&registration);
        rex_stop_reset();
        return;
    }
    CHECK(rex_stop_requested());
    rex_stop_reset();

    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    memset(&event, 0, sizeof(event));
    tid = (TID)_beginthread(async_signal_thread, NULL, 64U * 1024U, NULL);
    CHECK(tid != (TID)-1);
    result = rex_loop_wait_event(loop, &event, 5000U, &has_event);
    CHECK(result == REX_ERR_INTERRUPTED);
    CHECK(rex_stop_requested());
    if (tid != (TID)-1)
        CHECK(join_thread(tid));
    (void)DosSetSignalExceptionFocus(FALSE, &times);
    (void)DosUnsetExceptionHandler(&registration);
    rex_stop_reset();
    rex_loop_close(loop);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--spawn-helper") == 0)
        return rex_spawn_helper(argc, argv);
    test_stop_api();
    test_loop_timeout();
    test_loop_owner_guard();
    test_spawn_owner_guard();
    test_open_failures();
    test_spawn_api_failures();
    test_spawn_watchdog_failure();
    test_self_test_failure();
    test_async_stop();
    test_async_signal_stop();
    if (failures != 0) {
        fprintf(stderr, "%d OS/2 port test failure(s)\n", failures);
        return 1;
    }
    printf("os2 port tests passed\n");
    return 0;
}
