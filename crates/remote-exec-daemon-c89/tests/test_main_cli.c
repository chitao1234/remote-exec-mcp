/* Shared CLI argument checks against the built daemon executable. */

#include <stdio.h>
#include <string.h>

#include "rex/rex_block.h"
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"

#if defined(REX_PLATFORM_OS2)
#define INCL_DOS
#include <os2.h>
#define CLI_DAEMON "remote-exec-daemon-c89.exe"
#define CLI_RUNNER "run-tests.exe"
#define CLI_SHELL "cmd.exe"
#define CLI_BAD_SHELL "C:\\C89NOEXE\\SHELL.EXE"
#else
#include <unistd.h>
#define CLI_DAEMON "./remote-exec-daemon-c89"
#define CLI_RUNNER "./run-tests"
#define CLI_SHELL "/bin/sh"
#define CLI_BAD_SHELL "/c89-no-executable/shell"
#endif

#define CLI_TIMEOUT_MS 5000U
#define CLI_POOL_BLOCK_BYTES 4096U
#define CLI_POOL_BLOCK_COUNT 4U
#define CLI_CAPTURE_BYTES 8192U

static unsigned failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

static int run_program_case(const char *program, const char *arguments, int expected_exit)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_source *source = NULL;
    rex_proc *proc = NULL;
    rex_spawn_req request;
    rex_source_view view;
    rex_event event;
    rex_error error;
    char command[512];
    rex_time deadline;
    int ok = 0;

    if (snprintf(command, sizeof(command), "%s %s", program, arguments) < 0
        || strlen(command) >= sizeof(command))
        return 0;
    rex_error_clear(&error);
    if (rex_block_pool_init(&pool, CLI_POOL_BLOCK_BYTES, CLI_POOL_BLOCK_COUNT, &error) != REX_OK)
        return 0;
    if (rex_loop_open(&loop, &error) != REX_OK)
        goto done_pool;
    if (rex_spawner_open(&spawner, &error) != REX_OK)
        goto done_loop;
    rex_loop_set_reaper(loop, rex_spawner_reap, spawner);
    if (rex_source_open(&source, loop, 1U, CLI_CAPTURE_BYTES, &error) != REX_OK)
        goto done_spawner;

    memset(&request, 0, sizeof(request));
    request.shell = CLI_SHELL;
    request.command = command;
    request.workdir = ".";
    request.spawn_timeout_ms = CLI_TIMEOUT_MS;
    request.source = source;
    if (rex_spawn(spawner, &pool, &request, 1U, &proc, &error) != REX_OK)
        goto done_source;

    deadline = rex_time_add(rex_time_now(), rex_duration_ms(CLI_TIMEOUT_MS));
    for (;;) {
        rex_result waited;
        rex_bool has_event = REX_FALSE;

        (void)rex_source_read(source, 0U, NULL, 0U, &view);
        if (view.process != REX_PROCESS_RUNNING && view.capture != REX_CAPTURE_OPEN)
            break;
        if (rex_time_reached(rex_time_now(), deadline))
            goto done_proc;
        waited = rex_loop_wait_event(loop, &event, 50U, &has_event);
        if (waited != REX_OK)
            goto done_proc;
    }
    ok = view.process == REX_PROCESS_EXITED && view.capture == REX_CAPTURE_EOF
         && view.exit_signal == 0 && view.exit_code == expected_exit;

done_proc:
    rex_proc_release(proc);
done_source:
    rex_source_release(source);
done_spawner:
    rex_spawner_close(spawner);
done_loop:
    rex_loop_close(loop);
done_pool:
    rex_block_pool_free(&pool);
    return ok;
}

static int run_cli_case(const char *arguments, int expected_exit)
{
    return run_program_case(CLI_DAEMON, arguments, expected_exit);
}

static int write_invalid_config(void)
{
    FILE *file = fopen("cli-invalid.ini", "w");
    int ok;

    if (file == NULL)
        return 0;
    ok = fprintf(file, "log_level = not-a-level\n") > 0;
    if (fclose(file) != 0)
        ok = 0;
    return ok;
}

static int write_self_test_failure_config(void)
{
    FILE *file = fopen("cli-self-test-fail.ini", "w");
    int ok;

    if (file == NULL)
        return 0;
    ok = fprintf(file, "default_shell = %s\n", CLI_BAD_SHELL) > 0;
    if (fclose(file) != 0)
        ok = 0;
    return ok;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--spawn-helper") == 0)
        return rex_spawn_helper(argc, argv);
    CHECK(write_invalid_config());
    CHECK(write_self_test_failure_config());
    CHECK(run_cli_case("", 2));
    CHECK(run_cli_case("--help", 0));
    CHECK(run_cli_case("--unknown", 2));
    CHECK(run_cli_case("daemon-c89.example.ini daemon-c89.example.ini", 2));
    CHECK(run_cli_case("cli-invalid.ini", 1));
    CHECK(run_cli_case("--self-test", 0));
    CHECK(run_cli_case("--self-test cli-invalid.ini", 1));
    CHECK(run_cli_case("--self-test cli-self-test-fail.ini", 1));
    CHECK(run_cli_case("--spawn-helper", 1));
    CHECK(run_program_case(CLI_RUNNER, "--spawn-helper", 1));
    remove("cli-invalid.ini");
    remove("cli-self-test-fail.ini");
    if (failures != 0U) {
        fprintf(stderr, "%u CLI test failure(s)\n", failures);
        return 1;
    }
    printf("main CLI tests passed\n");
    return 0;
}
