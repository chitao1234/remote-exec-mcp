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
#define CLI_PEER "test-peer.exe"
#define CLI_CORE "test-core.exe"
#define CLI_SHELL "cmd.exe"
#define CLI_BAD_SHELL "C:\\C89NOEXE\\SHELL.EXE"
#else
#include <unistd.h>
#define CLI_DAEMON "./remote-exec-daemon-c89"
#define CLI_RUNNER "./run-tests"
#define CLI_PEER "./test-peer"
#define CLI_CORE "./test-core"
#define CLI_SHELL "/bin/sh"
#define CLI_BAD_SHELL "/c89-no-executable/shell"
#endif

#define CLI_TIMEOUT_MS 5000U
#define CLI_POOL_BLOCK_BYTES 4096U
#define CLI_POOL_BLOCK_COUNT 4U
#define CLI_CAPTURE_BYTES 8192U
#define CLI_MANIFEST "tests.txt"

static unsigned failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

static int run_program_case_capture(
    const char *program,
    const char *arguments,
    int expected_exit,
    char *output,
    size_t output_capacity
)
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

    if (output != NULL && output_capacity != 0U)
        output[0] = '\0';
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
    if (output != NULL && output_capacity != 0U) {
        rex_size copied = rex_source_read(source, 0U, output, output_capacity - 1U, &view);

        output[copied] = '\0';
    }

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

static int run_program_case(const char *program, const char *arguments, int expected_exit)
{
    return run_program_case_capture(program, arguments, expected_exit, NULL, 0U);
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

static int read_runner_manifest(char *contents, size_t capacity, size_t *length)
{
    FILE *file = fopen(CLI_MANIFEST, "rb");
    size_t got;
    int ok;

    if (file == NULL)
        return 0;
    got = fread(contents, 1U, capacity, file);
    ok = !ferror(file) && got < capacity;
    if (fclose(file) != 0)
        ok = 0;
    if (!ok)
        return 0;
    *length = got;
    return 1;
}

static int write_runner_manifest(const char *contents)
{
    FILE *file = fopen(CLI_MANIFEST, "wb");
    size_t length = strlen(contents);
    int ok;

    if (file == NULL)
        return 0;
    ok = fwrite(contents, 1U, length, file) == length;
    if (fclose(file) != 0)
        ok = 0;
    return ok;
}

static int write_long_runner_manifest(void)
{
    FILE *file = fopen(CLI_MANIFEST, "wb");
    size_t index;
    int ok = 1;

    if (file == NULL)
        return 0;
    if (fputs("long ", file) == EOF)
        ok = 0;
    for (index = 0U; ok && index < 1100U; ++index) {
        if (fputc('x', file) == EOF)
            ok = 0;
    }
    if (ok && fputc('\n', file) == EOF)
        ok = 0;
    if (fclose(file) != 0)
        ok = 0;
    return ok;
}

static int restore_runner_manifest(const char *contents, size_t length)
{
    FILE *file = fopen(CLI_MANIFEST, "wb");
    int ok;

    if (file == NULL)
        return 0;
    ok = fwrite(contents, 1U, length, file) == length;
    if (fclose(file) != 0)
        ok = 0;
    return ok;
}

static void test_runner_cli(void)
{
    char saved_manifest[4096];
    size_t saved_length = 0U;
    char output[CLI_CAPTURE_BYTES];

    if (!read_runner_manifest(saved_manifest, sizeof(saved_manifest), &saved_length)) {
        CHECK(0);
        return;
    }
    CHECK(saved_length != 0U);
    if (saved_length == 0U)
        return;

    CHECK(run_program_case_capture(CLI_RUNNER, "--help", 0, output, sizeof(output)));
    CHECK(strstr(output, "usage:") != NULL);
    CHECK(run_program_case_capture(CLI_RUNNER, "--list", 0, output, sizeof(output)));
    CHECK(strstr(output, "runtime") != NULL);
    CHECK(run_program_case_capture(CLI_RUNNER, "unknown-test", 2, output, sizeof(output)));
    CHECK(strstr(output, "unknown test unknown-test") != NULL);
    CHECK(run_program_case_capture(CLI_RUNNER, "runtime runtime", 2, output, sizeof(output)));
    CHECK(strstr(output, "selected more than once") != NULL);

    CHECK(write_runner_manifest("broken\n"));
    CHECK(run_program_case_capture(CLI_RUNNER, "--list", 2, output, sizeof(output)));
    CHECK(strstr(output, "has no command") != NULL);
    CHECK(write_runner_manifest("repeat echo first\nrepeat echo second\n"));
    CHECK(run_program_case_capture(CLI_RUNNER, "--list", 2, output, sizeof(output)));
    CHECK(strstr(output, "repeats repeat") != NULL);
    CHECK(write_long_runner_manifest());
    CHECK(run_program_case_capture(CLI_RUNNER, "--list", 2, output, sizeof(output)));
    CHECK(strstr(output, "is too long") != NULL);

    CHECK(write_runner_manifest("probe " CLI_PEER " --exit 7\n"));
    CHECK(run_program_case_capture(CLI_RUNNER, "probe", 1, output, sizeof(output)));
    CHECK(strstr(output, "exit=7") != NULL);
    CHECK(write_runner_manifest("probe " CLI_PEER " --exit 0\n"));
    CHECK(run_program_case_capture(CLI_RUNNER, "probe", 0, output, sizeof(output)));
    CHECK(strstr(output, "1 passed, 0 failed") != NULL);

    CHECK(restore_runner_manifest(saved_manifest, saved_length));
}

static void test_case_selection(void)
{
    char output[CLI_CAPTURE_BYTES];

    CHECK(run_program_case_capture(CLI_CORE, "--list", 0, output, sizeof(output)));
    CHECK(strstr(output, "block-pool") != NULL);
    CHECK(strstr(output, "CASE ") == NULL);
    CHECK(run_program_case_capture(CLI_CORE, "--case block-pool", 0, output, sizeof(output)));
    CHECK(strstr(output, "1 passed, 0 failed") != NULL);
    CHECK(run_program_case(CLI_CORE, "--case missing-case", 2));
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
    test_runner_cli();
    test_case_selection();
    remove("cli-invalid.ini");
    remove("cli-self-test-fail.ini");
    if (failures != 0U) {
        fprintf(stderr, "%u CLI test failure(s)\n", failures);
        return 1;
    }
    printf("main CLI tests passed\n");
    return 0;
}
