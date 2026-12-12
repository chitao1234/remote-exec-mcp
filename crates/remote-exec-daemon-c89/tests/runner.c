/*
 * Test runner for the prebuilt C89 test binaries.
 *
 * Reads tests.txt next to the executable (one "name command..." per line),
 * runs the selected tests through the platform runtime, and reports duration and
 * exit status.  Combined stdout/stderr goes to run-tests-logs under TMP; the
 * tail is printed when a test fails.
 */

#include "rex/rex_platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(REX_PLATFORM_OS2)
#include <direct.h>
#include <process.h>
#define runner_mkdir(path) mkdir(path)
#else
#include <sys/types.h>
#include <unistd.h>
#define runner_mkdir(path) mkdir((path), 0755)
#endif

#include "rex/rex_block.h"
#include "rex/rex_buf.h"
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"

#define RUNNER_MAX_TESTS 32
#define RUNNER_LINE_BYTES 1024
#define RUNNER_NAME_BYTES 64
#define RUNNER_PATH_BYTES 512
#define RUNNER_TIMEOUT_MS 120000U
#define RUNNER_KILL_WAIT_MS 2000U
#define RUNNER_OUTPUT_GRACE_MS 1000U
#define RUNNER_POLL_MS 100U
#define RUNNER_TAIL_BYTES 8192U
#define RUNNER_CAPTURE_BYTES (64U * 1024U)
#define RUNNER_BLOCK_BYTES 16384U
#define RUNNER_BLOCK_COUNT 8U
#define RUNNER_MANIFEST "tests.txt"
#define RUNNER_LOG_DIR "run-tests-logs"

typedef struct {
    char name[RUNNER_NAME_BYTES];
    char command[RUNNER_LINE_BYTES];
} runner_test;

typedef struct {
    const char *name;
    unsigned long duration_ms;
    int exit_code;
    int exit_signal;
    int timed_out;
    int interrupted;
    int logged;
    rex_result error;
    rex_buf capture;
} runner_outcome;

static void usage(const char *program)
{
    fprintf(
        stderr,
        "usage: %s [--list] [--help] [test...]\n"
        "Runs tests.txt entries; without test names it runs all of them.\n",
        program
    );
}

static char *skip_space(char *text)
{
    while (*text == ' ' || *text == '\t')
        ++text;
    return text;
}

static void trim_right(char *text)
{
    rex_size length = strlen(text);

    while (length > 0U) {
        char last = text[length - 1U];
        if (last != ' ' && last != '\t')
            break;
        text[length - 1U] = '\0';
        --length;
    }
}

static int
build_path(const char *directory, const char *name, char separator, char *out, rex_size capacity)
{
    rex_size length = strlen(directory);
    rex_size name_length = strlen(name);

    if (length + name_length + 2U > capacity)
        return 0;
    memcpy(out, directory, length);
    if (length != 0U && directory[length - 1U] != '/' && directory[length - 1U] != '\\') {
        out[length] = separator;
        ++length;
    }
    memcpy(out + length, name, name_length + 1U);
    return 1;
}

static int find_test(const runner_test *tests, unsigned count, const char *name)
{
    unsigned index;

    for (index = 0U; index < count; ++index) {
        if (strcmp(tests[index].name, name) == 0)
            return (int)index;
    }
    return -1;
}

static int load_manifest(runner_test *tests, unsigned *count)
{
    FILE *file;
    char line[RUNNER_LINE_BYTES];
    unsigned line_number = 0U;
    unsigned total = 0U;

    *count = 0U;
    file = fopen(RUNNER_MANIFEST, "r");
    if (file == NULL) {
        fprintf(stderr, "run-tests: cannot open %s\n", RUNNER_MANIFEST);
        return 0;
    }
    while (fgets(line, (int)sizeof(line), file) != NULL) {
        char *start;
        char *name;
        char *command;
        rex_size length;

        ++line_number;
        length = strlen(line);
        if (length == (rex_size)(sizeof(line) - 1U) && line[length - 1U] != '\n' && !feof(file)) {
            fprintf(stderr, "run-tests: %s line %u is too long\n", RUNNER_MANIFEST, line_number);
            fclose(file);
            return 0;
        }
        while (length > 0U && (line[length - 1U] == '\n' || line[length - 1U] == '\r')) {
            line[length - 1U] = '\0';
            --length;
        }
        start = skip_space(line);
        if (*start == '\0' || *start == '#')
            continue;
        name = start;
        while (*start != '\0' && *start != ' ' && *start != '\t')
            ++start;
        if (*start != '\0') {
            *start = '\0';
            ++start;
        }
        command = skip_space(start);
        trim_right(command);
        if (*command == '\0') {
            fprintf(stderr, "run-tests: %s line %u has no command\n", RUNNER_MANIFEST, line_number);
            fclose(file);
            return 0;
        }
        if (strlen(name) >= RUNNER_NAME_BYTES) {
            fprintf(
                stderr,
                "run-tests: %s line %u name is too long\n",
                RUNNER_MANIFEST,
                line_number
            );
            fclose(file);
            return 0;
        }
        if (find_test(tests, total, name) >= 0) {
            fprintf(
                stderr,
                "run-tests: %s line %u repeats %s\n",
                RUNNER_MANIFEST,
                line_number,
                name
            );
            fclose(file);
            return 0;
        }
        if (total >= RUNNER_MAX_TESTS) {
            fprintf(stderr, "run-tests: too many tests in %s\n", RUNNER_MANIFEST);
            fclose(file);
            return 0;
        }
        snprintf(tests[total].name, sizeof(tests[total].name), "%s", name);
        snprintf(tests[total].command, sizeof(tests[total].command), "%s", command);
        ++total;
    }
    if (ferror(file)) {
        fprintf(stderr, "run-tests: cannot read %s\n", RUNNER_MANIFEST);
        fclose(file);
        return 0;
    }
    fclose(file);
    if (total == 0U) {
        fprintf(stderr, "run-tests: %s has no tests\n", RUNNER_MANIFEST);
        return 0;
    }
    *count = total;
    return 1;
}

/* Uses the executable directory so relative manifest commands work from any
   current directory. */
static int enter_module_directory(const char *argv0)
{
    char path[RUNNER_PATH_BYTES];
    rex_error error;
    char *separator = NULL;
    rex_size index;

    rex_error_clear(&error);
    if (rex_platform_self_path(path, sizeof(path), &error) != REX_OK) {
        if (argv0 == NULL || argv0[0] == '\0')
            return 1;
        snprintf(path, sizeof(path), "%s", argv0);
    }
    for (index = 0U; path[index] != '\0'; ++index) {
        if (path[index] == '/' || path[index] == '\\')
            separator = path + index;
    }
    if (separator == NULL)
        return 1;
    *separator = '\0';
    if (chdir(path) != 0) {
        fprintf(stderr, "run-tests: cannot enter %s\n", path);
        return 0;
    }
    return 1;
}

static int prepare_log_dir(char *out, rex_size capacity, char separator)
{
    const char *temp = getenv("TMP");
    struct stat info;

    if (temp == NULL || temp[0] == '\0')
        temp = getenv("TEMP");
#if defined(REX_PLATFORM_OS2)
    if (temp == NULL || temp[0] == '\0') {
        out[0] = '\0';
        return 0;
    }
#else
    if (temp == NULL || temp[0] == '\0')
        temp = getenv("TMPDIR");
    if (temp == NULL || temp[0] == '\0')
        temp = "/tmp";
#endif
    if (!build_path(temp, RUNNER_LOG_DIR, separator, out, capacity)) {
        out[0] = '\0';
        return 0;
    }
    if (runner_mkdir(out) == 0)
        return 1;
    return stat(out, &info) == 0 && (info.st_mode & S_IFMT) == S_IFDIR;
}

static int make_log_path(
    const char *log_dir,
    char separator,
    const char *name,
    const char *run_id,
    char *out,
    rex_size capacity
)
{
    char file_name[RUNNER_NAME_BYTES + 80U];

    snprintf(file_name, sizeof(file_name), "%s.%s.log", name, run_id);
    return build_path(log_dir, file_name, separator, out, capacity);
}

static void print_log_tail(const char *path)
{
    FILE *file;
    char buffer[RUNNER_TAIL_BYTES + 1U];
    size_t got;
    long size;
    long offset;
    rex_size index;
    int line_start = 1;

    file = fopen(path, "rb");
    if (file == NULL)
        return;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return;
    }
    size = ftell(file);
    if (size < 0) {
        fclose(file);
        return;
    }
    offset = (size > (long)RUNNER_TAIL_BYTES) ? size - (long)RUNNER_TAIL_BYTES : 0;
    if (fseek(file, offset, SEEK_SET) != 0) {
        fclose(file);
        return;
    }
    got = fread(buffer, 1U, sizeof(buffer) - 1U, file);
    fclose(file);
    buffer[got] = '\0';
    if (offset > 0)
        fputs("    ...\n", stderr);
    for (index = 0U; index < (rex_size)got; ++index) {
        if (line_start) {
            fputs("    ", stderr);
            line_start = 0;
        }
        fputc(buffer[index], stderr);
        if (buffer[index] == '\n')
            line_start = 1;
    }
    if (!line_start)
        fputc('\n', stderr);
    fflush(stderr);
}

static void print_capture_tail(const rex_buf *capture)
{
    const rex_u8 *data;
    rex_size length;
    rex_size index;
    int line_start = 1;

    if (capture == NULL || capture->len == 0U)
        return;
    data = capture->data;
    length = capture->len;
    if (length > RUNNER_TAIL_BYTES) {
        data += length - RUNNER_TAIL_BYTES;
        length = RUNNER_TAIL_BYTES;
        fputs("    ...\n", stderr);
    }
    for (index = 0U; index < length; ++index) {
        if (line_start) {
            fputs("    ", stderr);
            line_start = 0;
        }
        fputc(data[index], stderr);
        if (data[index] == (rex_u8)'\n')
            line_start = 1;
    }
    if (!line_start)
        fputc('\n', stderr);
    fflush(stderr);
}

static int outcome_failed(const runner_outcome *outcome)
{
    return outcome->interrupted || outcome->timed_out || outcome->error != REX_OK
           || outcome->exit_signal != 0 || outcome->exit_code != 0;
}

static void print_outcome(const runner_outcome *outcome)
{
    char detail[64];
    const char *label;

    if (outcome->interrupted) {
        label = "FAIL";
        snprintf(detail, sizeof(detail), "interrupted");
    } else if (outcome->timed_out) {
        label = "FAIL";
        snprintf(detail, sizeof(detail), "timeout");
    } else if (outcome->error != REX_OK) {
        label = "FAIL";
        snprintf(detail, sizeof(detail), "error=%s", rex_result_name(outcome->error));
    } else if (outcome->exit_signal != 0) {
        label = "FAIL";
        snprintf(detail, sizeof(detail), "signal=%d", outcome->exit_signal);
    } else if (outcome->exit_code != 0) {
        label = "FAIL";
        snprintf(detail, sizeof(detail), "exit=%d", outcome->exit_code);
    } else {
        label = " OK ";
        snprintf(detail, sizeof(detail), "exit=0");
    }
    printf("[%s] %-12s %6lu ms  %s\n", label, outcome->name, outcome->duration_ms, detail);
    fflush(stdout);
}

static rex_result capture_log(
    rex_source *source,
    rex_u64 *cursor,
    FILE **log,
    rex_buf *capture,
    rex_source_view *view,
    rex_size budget
)
{
    char scratch[4096];
    rex_size copied;
    rex_size used = 0U;

    do {
        rex_size capacity = sizeof(scratch);

        if (capacity > budget - used)
            capacity = budget - used;
        copied = rex_source_read(source, *cursor, scratch, capacity, view);
        if (copied != 0U) {
            rex_result result;

            if (*log != NULL && fwrite(scratch, 1U, copied, *log) != copied) {
                fclose(*log);
                *log = NULL;
            }
            if (capture != NULL) {
                if (capture->len + copied > RUNNER_CAPTURE_BYTES) {
                    rex_size drop = capture->len + copied - RUNNER_CAPTURE_BYTES;
                    if (drop > capture->len)
                        drop = capture->len;
                    rex_buf_consume(capture, drop);
                }
                if (rex_buf_append(capture, scratch, copied, NULL) != REX_OK)
                    rex_buf_clear(capture);
            }
            *cursor += copied;
            used += copied;
            result = rex_source_submit(source, *cursor);
            if (result != REX_OK)
                return result;
        }
    } while (copied != 0U && used < budget);
    return REX_OK;
}

static void run_one(
    rex_loop *loop,
    rex_spawner *spawner,
    rex_block_pool *blocks,
    const runner_test *test,
    const char *log_path,
    int *logs_enabled,
    runner_outcome *outcome
)
{
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_u64 cursor = 0U;
    rex_error error;
    rex_event event;
    rex_result result;
    FILE *log = NULL;
    rex_time start;
    rex_time end;
    rex_time deadline;
    rex_time exit_time;
    int finished = 0;

    memset(outcome, 0, sizeof(*outcome));
    outcome->name = test->name;

    if (log_path != NULL && log_path[0] != '\0') {
        log = fopen(log_path, "wb");
        if (log == NULL) {
            fprintf(stderr, "run-tests: cannot write %s\n", log_path);
            fprintf(stderr, "run-tests: continuing without log files\n");
            *logs_enabled = 0;
        } else {
            outcome->logged = 1;
        }
    }

    memset(&request, 0, sizeof(request));
    request.command = test->command;
    request.spawn_timeout_ms = 10000U;
    rex_error_clear(&error);
    start = rex_time_now();
    result = rex_source_open(&source, loop, 1U, 256U * 1024U, &error);
    if (result == REX_OK) {
        request.source = source;
        result = rex_spawn(spawner, blocks, &request, 1U, &proc, &error);
    }
    if (result != REX_OK) {
        outcome->error = result;
        end = rex_time_now();
        outcome->duration_ms = (unsigned long)rex_duration_value(rex_time_since(start, end));
        rex_source_release(source);
        if (log != NULL)
            fclose(log);
        return;
    }

    deadline = rex_time_add(start, rex_duration_ms(RUNNER_TIMEOUT_MS));
    for (;;) {
        rex_time now = rex_time_now();
        rex_bool has_event = REX_FALSE;
        rex_result waited;

        result = capture_log(source, &cursor, &log, &outcome->capture, &view, 64U * 1024U);
        if (result != REX_OK) {
            outcome->error = result;
            break;
        }
        if (view.process == REX_PROCESS_EXITED && !finished) {
            finished = 1;
            exit_time = now;
            outcome->exit_code = view.exit_code;
            outcome->exit_signal = view.exit_signal;
        }
        if (view.capture == REX_CAPTURE_FAILED || view.capture == REX_CAPTURE_CANCELLED
            || view.process == REX_PROCESS_WAIT_FAILED) {
            outcome->error = view.result != REX_OK ? view.result : REX_ERR_IO;
            /* Capture failure freezes the accepted prefix. Drain all of it
               before release can discard the ring, even across the budget. */
            if (view.capture == REX_CAPTURE_FAILED && cursor < view.next_offset)
                continue;
            break;
        }
        if (!finished) {
            if (rex_stop_requested()) {
                outcome->interrupted = 1;
                rex_proc_kill(proc);
                break;
            }
            if (rex_time_reached(now, deadline)) {
                if (!outcome->timed_out) {
                    outcome->timed_out = 1;
                    rex_proc_kill(proc);
                    deadline = rex_time_add(now, rex_duration_ms(RUNNER_KILL_WAIT_MS));
                } else {
                    outcome->error = REX_ERR_TIMEOUT;
                    break;
                }
            }
        } else if ((view.capture == REX_CAPTURE_EOF && cursor == view.next_offset)
                   || rex_time_reached(
                       now,
                       rex_time_add(exit_time, rex_duration_ms(RUNNER_OUTPUT_GRACE_MS))
                   )) {
            break;
        }

        if (cursor < view.next_offset)
            continue;
        waited = rex_loop_wait_event(loop, &event, RUNNER_POLL_MS, &has_event);
        if (waited != REX_OK) {
            outcome->error = waited;
            break;
        }
    }

    rex_proc_release(proc);
    result = capture_log(source, &cursor, &log, &outcome->capture, &view, REX_SIZE_MAX);
    if (result != REX_OK && outcome->error == REX_OK)
        outcome->error = result;
    if (!finished && view.process == REX_PROCESS_EXITED) {
        outcome->exit_code = view.exit_code;
        outcome->exit_signal = view.exit_signal;
    }
    if (outcome->error == REX_OK
        && (view.capture == REX_CAPTURE_FAILED || view.process == REX_PROCESS_WAIT_FAILED))
        outcome->error = view.result != REX_OK ? view.result : REX_ERR_IO;
    rex_source_release(source);
    end = rex_time_now();
    outcome->duration_ms = (unsigned long)rex_duration_value(rex_time_since(start, end));
    if (log != NULL && fclose(log) != 0) {
        fprintf(stderr, "run-tests: cannot finish %s\n", log_path);
        *logs_enabled = 0;
    }
}

int main(int argc, char **argv)
{
    runner_test tests[RUNNER_MAX_TESTS];
    unsigned test_count = 0U;
    unsigned selected[RUNNER_MAX_TESTS];
    unsigned selected_count = 0U;
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_error error;
    char log_dir[RUNNER_PATH_BYTES];
    char run_id[64];
    char separator;
    int logs_enabled = 1;
    int list_only = 0;
    int passed = 0;
    int failed = 0;
    int interrupted = 0;
    rex_time started;
    unsigned index;
    int argument;

    if (argc > 1 && strcmp(argv[1], "--spawn-helper") == 0)
        return rex_spawn_helper(argc, argv);

    for (argument = 1; argument < argc; ++argument) {
        if (strcmp(argv[argument], "--help") == 0 || strcmp(argv[argument], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(argv[argument], "--list") == 0) {
            list_only = 1;
        } else if (argv[argument][0] == '-') {
            usage(argv[0]);
            return 2;
        }
    }

    if (!enter_module_directory((argc > 0) ? argv[0] : NULL))
        return 2;
    if (!load_manifest(tests, &test_count))
        return 2;

    if (list_only) {
        for (index = 0U; index < test_count; ++index)
            printf("%s\n", tests[index].name);
        return 0;
    }

    if (argc <= 1) {
        for (index = 0U; index < test_count; ++index)
            selected[selected_count++] = index;
    } else {
        for (argument = 1; argument < argc; ++argument) {
            int found;
            unsigned previous;

            if (strcmp(argv[argument], "--list") == 0)
                continue;
            found = find_test(tests, test_count, argv[argument]);
            if (found < 0) {
                fprintf(stderr, "run-tests: unknown test %s\n", argv[argument]);
                return 2;
            }
            for (previous = 0U; previous < selected_count; ++previous) {
                if (selected[previous] == (unsigned)found) {
                    fprintf(
                        stderr,
                        "run-tests: test %s was selected more than once\n",
                        argv[argument]
                    );
                    return 2;
                }
            }
            selected[selected_count++] = (unsigned)found;
        }
    }

    rex_error_clear(&error);
    rex_stop_reset();
    if (rex_stop_install(&error) != REX_OK) {
        fprintf(stderr, "run-tests: %s\n", error.message);
        return 2;
    }
    if (rex_loop_open(&loop, &error) != REX_OK) {
        fprintf(stderr, "run-tests: %s\n", error.message);
        return 2;
    }
    if (rex_spawner_open(&spawner, &error) != REX_OK) {
        fprintf(stderr, "run-tests: %s\n", error.message);
        rex_loop_close(loop);
        return 2;
    }
    rex_loop_set_reaper(loop, rex_spawner_reap, spawner);
    if (rex_block_pool_init(&pool, RUNNER_BLOCK_BYTES, RUNNER_BLOCK_COUNT, &error) != REX_OK) {
        fprintf(stderr, "run-tests: %s\n", error.message);
        rex_spawner_close(spawner);
        rex_loop_close(loop);
        return 2;
    }
    separator = (strcmp(rex_platform_name(), "os2") == 0) ? '\\' : '/';
    if (!prepare_log_dir(log_dir, sizeof(log_dir), separator)) {
        log_dir[0] = '\0';
        logs_enabled = 0;
        fprintf(stderr, "run-tests: cannot prepare a log directory\n");
    }

    snprintf(
        run_id,
        sizeof(run_id),
        "%lu-%lu",
        (unsigned long)getpid(),
        (unsigned long)rex_time_ms(rex_time_now())
    );
    started = rex_time_now();
    for (index = 0U; index < selected_count; ++index) {
        const runner_test *test = &tests[selected[index]];
        runner_outcome outcome;
        char log_path[RUNNER_PATH_BYTES];

        log_path[0] = '\0';
        printf("[ RUN] %s\n", test->name);
        fflush(stdout);
        if (logs_enabled && log_dir[0] != '\0') {
            if (!make_log_path(
                    log_dir,
                    separator,
                    test->name,
                    run_id,
                    log_path,
                    sizeof(log_path)
                )) {
                log_path[0] = '\0';
                logs_enabled = 0;
            }
        }
        run_one(loop, spawner, &pool, test, log_path, &logs_enabled, &outcome);
        print_outcome(&outcome);
        if (outcome.interrupted)
            interrupted = 1;
        if (!outcome_failed(&outcome)) {
            ++passed;
            rex_buf_free(&outcome.capture);
            continue;
        }
        ++failed;
        if (outcome.capture.len != 0U)
            print_capture_tail(&outcome.capture);
        else if (outcome.logged)
            print_log_tail(log_path);
        if (outcome.logged)
            fprintf(stderr, "    log: %s\n", log_path);
        rex_buf_free(&outcome.capture);
        if (interrupted)
            break;
    }

    {
        rex_u64 total_ms = rex_duration_value(rex_time_since(started, rex_time_now()));

        printf(
            "\n%d passed, %d failed in %lu.%03lu s\n",
            passed,
            failed,
            (unsigned long)(total_ms / 1000U),
            (unsigned long)(total_ms % 1000U)
        );
        if (logs_enabled && log_dir[0] != '\0')
            printf("logs: %s\n", log_dir);
    }

    rex_block_pool_free(&pool);
    rex_spawner_close(spawner);
    rex_loop_close(loop);
    if (interrupted)
        return 130;
    return (failed != 0) ? 1 : 0;
}
