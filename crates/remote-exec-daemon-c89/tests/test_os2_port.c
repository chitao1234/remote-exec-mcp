/*
 * OS/2 port tests: stop flags, loop owner guard, spawner owner guard,
 * startup failures, and CRT signals interrupting a blocking loop wait.
 *
 * This suite links the real port_os2.c, not the fake backend.
 */

#include <signal.h>
#include <stdio.h>
#include <string.h>

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>
#include <process.h>

#include "rex/rex_block.h"
#include "rex/rex_config.h"
#include "rex/rex_core.h"
#include "rex/rex_loop.h"
#include "rex/rex_mutex.h"
#include "rex/rex_platform.h"
#include "rex/rex_source.h"
#include "rex/rex_spawn.h"
#include "rex/rex_time_raw.h"
#include "test_port_shared.h"

static int failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

typedef struct {
    int signal_number;
    rex_result install_result;
    int raise_result;
} signal_probe;

static void async_stop_thread(void *argument)
{
    REX_UNUSED(argument);
    DosSleep(50U);
    rex_stop_request();
    _endthread();
}

static void async_signal_thread(void *argument)
{
    signal_probe *probe = (signal_probe *)argument;
    rex_error err;

    DosSleep(50U);
    rex_error_clear(&err);
    /* raise() dispatches on this CRT thread, so install its handler here too. */
    probe->install_result = rex_stop_install(&err);
    probe->raise_result = probe->install_result == REX_OK ? raise(probe->signal_number) : -1;
    _endthread();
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
    rex_stop_reset();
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
    CHECK(rex_stop_install(&err) == REX_OK);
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
    if (api == REX_OS2_TEST_FAIL_EXEC_PGM)
        CHECK(strstr(err.message, "OS/2 spawn helper") != NULL);
    if (api == REX_OS2_TEST_FAIL_NP_CONNECT_THREAD || api == REX_OS2_TEST_FAIL_NP_CLIENT_THREAD)
        CHECK(strcmp(err.message, "cannot start named pipe threads") == 0);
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
    run_spawn_failure(REX_OS2_TEST_FAIL_HANDLE_STATE);
    run_spawn_failure(REX_OS2_TEST_FAIL_CREATE_PIPE);
    run_spawn_failure(REX_OS2_TEST_FAIL_WRITE);
    run_spawn_failure(REX_OS2_TEST_FAIL_THREAD);
    run_spawn_failure(REX_OS2_TEST_FAIL_NP_CONNECT_THREAD);
    run_spawn_failure(REX_OS2_TEST_FAIL_NP_CLIENT_THREAD);
}

static void test_close_file(HFILE *handle)
{
    if (*handle != (HFILE)0xFFFFFFFFUL) {
        DosClose(*handle);
        *handle = (HFILE)0xFFFFFFFFUL;
    }
}

static int run_helper_request(
    int fail_api,
    int interrupt_api,
    const ULONG *request,
    const char *payload,
    ULONG payload_len,
    char *status,
    size_t status_capacity
)
{
    HFILE request_read = (HFILE)0xFFFFFFFFUL;
    HFILE request_write = (HFILE)0xFFFFFFFFUL;
    HFILE status_read = (HFILE)0xFFFFFFFFUL;
    HFILE status_write = (HFILE)0xFFFFFFFFUL;
    ULONG transferred = 0U;
    ULONG status_len = 0U;
    char request_arg[16];
    char status_arg[16];
    char *argv[6];
    int result = -1;
    APIRET rc;

    status[0] = '\0';
    if (status_capacity < 2U)
        return -1;
    rc = DosCreatePipe(&request_read, &request_write, 4096UL);
    if (rc != NO_ERROR)
        goto cleanup;
    rc = DosCreatePipe(&status_read, &status_write, 4096UL);
    if (rc != NO_ERROR)
        goto cleanup;
    if (request != NULL) {
        rc = DosWrite(request_write, (PVOID)request, (ULONG)(4U * sizeof(ULONG)), &transferred);
        if (rc != NO_ERROR || transferred != (ULONG)(4U * sizeof(ULONG)))
            goto cleanup;
        if (payload_len != 0U) {
            rc = DosWrite(request_write, (PVOID)payload, payload_len, &transferred);
            if (rc != NO_ERROR || transferred != payload_len)
                goto cleanup;
        }
    }
    test_close_file(&request_write);
    snprintf(request_arg, sizeof(request_arg), "%d", (int)request_read);
    snprintf(status_arg, sizeof(status_arg), "%d", (int)status_write);
    argv[0] = (char *)"test-os2-port.exe";
    argv[1] = (char *)"--spawn-helper";
    argv[2] = request_arg;
    argv[3] = (char *)"0";
    argv[4] = (char *)"1";
    argv[5] = status_arg;
    rex_os2_test_fail_api(fail_api);
    rex_os2_test_interrupt_api(interrupt_api);
    result = rex_spawn_helper(6, argv);
    rex_os2_test_fail_api(REX_OS2_TEST_FAIL_NONE);
    rex_os2_test_interrupt_api(REX_OS2_TEST_INTERRUPT_NONE);
    test_close_file(&status_write);
    rc = DosRead(status_read, status, (ULONG)(status_capacity - 1U), &status_len);
    if (rc != NO_ERROR)
        status_len = 0U;
    status[status_len < status_capacity ? status_len : status_capacity - 1U] = '\0';

cleanup:
    rex_os2_test_fail_api(REX_OS2_TEST_FAIL_NONE);
    rex_os2_test_interrupt_api(REX_OS2_TEST_INTERRUPT_NONE);
    test_close_file(&request_read);
    test_close_file(&request_write);
    test_close_file(&status_read);
    test_close_file(&status_write);
    return result;
}

static void test_spawn_helper_failures(void)
{
    ULONG request[4];
    static const char command[] = "cmd.exeexit 0";
    char status[256];
    unsigned interrupts_before;

    CHECK(
        run_helper_request(
            REX_OS2_TEST_FAIL_READ,
            REX_OS2_TEST_INTERRUPT_NONE,
            NULL,
            NULL,
            0U,
            status,
            sizeof(status)
        )
        == 127
    );
    CHECK(strncmp(status, "Ecannot read spawn request", 26U) == 0);

    memset(request, 0, sizeof(request));
    request[0] = 0x00100001UL;
    interrupts_before = rex_os2_test_interrupt_count();
    CHECK(
        run_helper_request(
            REX_OS2_TEST_FAIL_NONE,
            REX_OS2_TEST_INTERRUPT_READ,
            request,
            NULL,
            0U,
            status,
            sizeof(status)
        )
        == 127
    );
    CHECK(strncmp(status, "Espawn request is too large", 27U) == 0);
    CHECK(rex_os2_test_interrupt_count() == interrupts_before + 1U);

    memset(request, 0, sizeof(request));
    rex_stop_reset();
    interrupts_before = rex_os2_test_interrupt_count();
    CHECK(
        run_helper_request(
            REX_OS2_TEST_FAIL_NONE,
            REX_OS2_TEST_INTERRUPT_STOP_READ,
            request,
            NULL,
            0U,
            status,
            sizeof(status)
        )
        == 127
    );
    CHECK(strncmp(status, "Ecannot read spawn request", 26U) == 0);
    CHECK(rex_stop_requested());
    CHECK(rex_os2_test_interrupt_count() == interrupts_before + 1U);
    rex_stop_reset();

    request[0] = 0U;
    request[1] = 7U;
    request[2] = 6U;
    request[3] = 0U;
    CHECK(
        run_helper_request(
            REX_OS2_TEST_FAIL_EXEC_PGM,
            REX_OS2_TEST_INTERRUPT_NONE,
            request,
            command,
            (ULONG)(sizeof(command) - 1U),
            status,
            sizeof(status)
        )
        == 127
    );
    CHECK(strncmp(status, "Ecannot start shell", 19U) == 0);
}

static int wait_spawn_start(rex_source *source, rex_source_view *view)
{
    rex_time deadline = rex_time_add(rex_time_now(), rex_duration_ms(5000U));

    for (;;) {
        rex_source_read(source, 0U, NULL, 0U, view);
        if (view->start != REX_START_PENDING)
            return 1;
        if (rex_time_reached(rex_time_now(), deadline))
            return 0;
        DosSleep(1U);
    }
}

static void test_spawn_interrupt_retry(int interrupt_api)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool blocks;
    rex_source *source = NULL;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_error err;
    unsigned interrupts_before = rex_os2_test_interrupt_count();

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
    rex_os2_test_interrupt_api(interrupt_api);
    CHECK(rex_spawn(spawner, &blocks, &request, 0U, &proc, &err) == REX_OK);
    rex_os2_test_interrupt_api(REX_OS2_TEST_INTERRUPT_NONE);
    CHECK(proc != NULL);
    {
        rex_source_view view;

        CHECK(wait_spawn_start(source, &view));
        CHECK(view.start == REX_START_OK);
    }
    CHECK(rex_os2_test_interrupt_count() == interrupts_before + 1U);
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(source);
    rex_spawner_close(spawner);
    rex_block_pool_free(&blocks);
    rex_loop_close(loop);
}

static void test_spawn_stop_interrupt(int interrupt_api)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool blocks;
    rex_source *source = NULL;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_error err;
    rex_result result;
    unsigned interrupts_before = rex_os2_test_interrupt_count();

    rex_error_clear(&err);
    memset(&blocks, 0, sizeof(blocks));
    rex_stop_reset();
    CHECK(rex_stop_install(&err) == REX_OK);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    CHECK(rex_spawner_open(&spawner, &err) == REX_OK);
    CHECK(rex_block_pool_init(&blocks, 4096U, 4U, &err) == REX_OK);
    CHECK(rex_source_open(&source, loop, 0U, 4096U, &err) == REX_OK);
    memset(&request, 0, sizeof(request));
    request.shell = "cmd.exe";
    request.command = "exit 0";
    request.workdir = ".";
    request.spawn_timeout_ms = 5000U;
    request.source = source;
    rex_os2_test_interrupt_api(interrupt_api);
    result = rex_spawn(spawner, &blocks, &request, 0U, &proc, &err);
    rex_os2_test_interrupt_api(REX_OS2_TEST_INTERRUPT_NONE);
    if (interrupt_api == REX_OS2_TEST_INTERRUPT_STOP_WRITE) {
        CHECK(result == REX_ERR_INTERRUPTED);
        CHECK(proc == NULL);
        CHECK(strcmp(err.message, "stop requested during OS/2 spawn") == 0);
    } else {
        rex_source_view view;

        CHECK(result == REX_OK);
        CHECK(proc != NULL);
        CHECK(wait_spawn_start(source, &view));
        CHECK(view.start == REX_START_FAILED);
        CHECK(view.start_result == REX_ERR_INTERRUPTED);
    }
    CHECK(rex_stop_requested());
    CHECK(rex_os2_test_interrupt_count() == interrupts_before + 1U);
    rex_stop_reset();
    if (proc != NULL)
        rex_proc_release(proc);
    if (source != NULL)
        rex_source_release(source);
    if (spawner != NULL)
        rex_spawner_close(spawner);
    rex_block_pool_free(&blocks);
    if (loop != NULL)
        rex_loop_close(loop);
}

static rex_proc *spawn_short_child(
    rex_loop **loop_out,
    rex_spawner **spawner_out,
    rex_block_pool *blocks,
    rex_source **source_out,
    rex_error *err
)
{
    rex_spawn_req request;
    rex_proc *proc = NULL;

    memset(blocks, 0, sizeof(*blocks));
    *loop_out = NULL;
    *spawner_out = NULL;
    *source_out = NULL;
    if (rex_loop_open(loop_out, err) != REX_OK || rex_spawner_open(spawner_out, err) != REX_OK
        || rex_block_pool_init(blocks, 4096U, 4U, err) != REX_OK
        || rex_source_open(source_out, *loop_out, 0U, 4096U, err) != REX_OK)
        return NULL;
    memset(&request, 0, sizeof(request));
    request.shell = "cmd.exe";
    request.command = "exit 0";
    request.workdir = ".";
    request.spawn_timeout_ms = 0U;
    request.source = *source_out;
    if (rex_spawn(*spawner_out, blocks, &request, 0U, &proc, err) != REX_OK)
        return NULL;
    return proc;
}

static void close_short_child(
    rex_loop *loop,
    rex_spawner *spawner,
    rex_block_pool *blocks,
    rex_source *source,
    rex_proc *proc
)
{
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(source);
    rex_spawner_close(spawner);
    rex_block_pool_free(blocks);
    rex_loop_close(loop);
}

static void test_wait_child_interrupt_retry(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool blocks;
    rex_source *source = NULL;
    rex_proc *proc;
    rex_source_view view;
    rex_error err;
    rex_event event;
    rex_bool has_event;
    rex_result waited;
    unsigned attempts;
    unsigned interrupts_before = rex_os2_test_interrupt_count();

    rex_error_clear(&err);
    rex_os2_test_interrupt_api(REX_OS2_TEST_INTERRUPT_WAIT_CHILD);
    proc = spawn_short_child(&loop, &spawner, &blocks, &source, &err);
    CHECK(proc != NULL);
    if (proc == NULL) {
        rex_os2_test_interrupt_api(REX_OS2_TEST_INTERRUPT_NONE);
        close_short_child(loop, spawner, &blocks, source, proc);
        return;
    }
    for (attempts = 0U; attempts < 100U; ++attempts) {
        rex_source_read(source, 0U, NULL, 0U, &view);
        if (view.process != REX_PROCESS_RUNNING)
            break;
        has_event = REX_FALSE;
        waited = rex_loop_wait_event(loop, &event, 100U, &has_event);
        CHECK(waited == REX_OK);
        if (waited != REX_OK)
            break;
    }
    rex_os2_test_interrupt_api(REX_OS2_TEST_INTERRUPT_NONE);
    CHECK(view.process == REX_PROCESS_EXITED);
    CHECK(view.result == REX_OK);
    CHECK(rex_os2_test_interrupt_count() == interrupts_before + 1U);
    close_short_child(loop, spawner, &blocks, source, proc);
}

static void test_wait_child_error(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool blocks;
    rex_source *source = NULL;
    rex_proc *proc;
    rex_source_view view;
    rex_error err;
    rex_event event;
    rex_bool has_event;
    rex_result waited;
    unsigned attempts;

    rex_error_clear(&err);
    rex_os2_test_fail_waiter(1);
    proc = spawn_short_child(&loop, &spawner, &blocks, &source, &err);
    CHECK(proc != NULL);
    if (proc == NULL) {
        rex_os2_test_fail_waiter(0);
        close_short_child(loop, spawner, &blocks, source, proc);
        return;
    }
    for (attempts = 0U; attempts < 100U; ++attempts) {
        rex_source_read(source, 0U, NULL, 0U, &view);
        if (view.process == REX_PROCESS_WAIT_FAILED)
            break;
        has_event = REX_FALSE;
        waited = rex_loop_wait_event(loop, &event, 100U, &has_event);
        CHECK(waited == REX_OK);
        if (waited != REX_OK)
            break;
    }
    rex_os2_test_fail_waiter(0);
    CHECK(view.process == REX_PROCESS_WAIT_FAILED);
    CHECK(view.result == REX_ERR_IO);
    CHECK(view.error_stage == REX_SOURCE_ERROR_WAIT);
    rex_os2_test_reap_proc(proc);
    close_short_child(loop, spawner, &blocks, source, proc);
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

static void test_sync_creation_failures(void)
{
    rex_mutex *mutex = (rex_mutex *)1;
    rex_condition *condition = (rex_condition *)1;
    rex_error err;

    rex_error_clear(&err);
    rex_os2_mutex_test_fail_api(REX_OS2_MUTEX_TEST_FAIL_MUTEX_CREATE);
    CHECK(rex_mutex_init(&mutex, &err) == REX_ERR_IO);
    CHECK(mutex == NULL);
    rex_os2_mutex_test_fail_api(REX_OS2_MUTEX_TEST_FAIL_EVENT_CREATE);
    CHECK(rex_condition_init(&condition, &err) == REX_ERR_IO);
    CHECK(condition == NULL);
    rex_os2_mutex_test_fail_api(REX_OS2_MUTEX_TEST_FAIL_NONE);

    CHECK(rex_mutex_init(&mutex, &err) == REX_OK);
    CHECK(rex_mutex_lock(mutex) == REX_OK);
    CHECK(rex_mutex_unlock(mutex) == REX_OK);
    rex_mutex_destroy(mutex);
    CHECK(rex_condition_init(&condition, &err) == REX_OK);
    rex_condition_destroy(condition);
    rex_mutex_destroy(NULL);
    rex_condition_destroy(NULL);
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

static void test_async_signal_stop(int signal_number)
{
    rex_loop *loop = NULL;
    rex_event event;
    rex_bool has_event = REX_FALSE;
    rex_error err;
    rex_result result;
    signal_probe probe;
    TID tid;

    rex_error_clear(&err);
    rex_stop_reset();
    CHECK(rex_stop_install(&err) == REX_OK);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    memset(&event, 0, sizeof(event));
    probe.signal_number = signal_number;
    probe.install_result = REX_ERR_IO;
    probe.raise_result = -1;
    tid = (TID)_beginthread(async_signal_thread, NULL, 64U * 1024U, &probe);
    CHECK(tid != (TID)-1);
    if (tid != (TID)-1) {
        result = rex_loop_wait_event(loop, &event, 5000U, &has_event);
        CHECK(result == REX_ERR_INTERRUPTED);
        CHECK(rex_stop_requested());
        CHECK(join_thread(tid));
        CHECK(probe.install_result == REX_OK);
        CHECK(probe.raise_result == 0);
    }
    rex_stop_reset();
    rex_loop_close(loop);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--spawn-helper") == 0)
        return rex_spawn_helper(argc, argv);
    test_stop_api();
    test_loop_timeout();
    test_open_failures();
    test_sync_creation_failures();
    test_spawn_api_failures();
    test_spawn_helper_failures();
    test_spawn_interrupt_retry(REX_OS2_TEST_INTERRUPT_WRITE);
    test_spawn_interrupt_retry(REX_OS2_TEST_INTERRUPT_STATUS_READ);
    test_spawn_stop_interrupt(REX_OS2_TEST_INTERRUPT_STOP_WRITE);
    test_spawn_stop_interrupt(REX_OS2_TEST_INTERRUPT_STOP_STATUS_READ);
    test_wait_child_interrupt_retry();
    test_wait_child_error();
    test_spawn_watchdog_failure();
    test_self_test_failure();
    CHECK(rex_test_port_shared_run() == 0);
    test_async_stop();
    test_async_signal_stop(SIGTERM);
    test_async_signal_stop(SIGINT);
    if (failures != 0) {
        fprintf(stderr, "%d OS/2 port test failure(s)\n", failures);
        return 1;
    }
    printf("os2 port tests passed\n");
    return 0;
}
