#include "rex/rex_core.h"

#include <stdio.h>
#include <string.h>

#include "rex/rex_buf.h"

#if defined(REX_PORT_TEST)
static const char *self_test_command_override;

void rex_core_test_self_test_command(const char *command)
{
    self_test_command_override = command;
}
#endif

const char *rex_stop_reason_name(rex_stop_reason reason)
{
    switch (reason) {
    case REX_STOP_SIGNAL:
        return "signal";
    case REX_STOP_SHUTDOWN:
        return "shutdown";
    case REX_STOP_COMPLETED:
        return "completed";
    case REX_STOP_ERROR:
        return "error";
    case REX_STOP_NONE:
        return "none";
    default:
        return "invalid";
    }
}

rex_result rex_core_init(
    rex_core *core,
    rex_loop *loop,
    rex_spawner *spawner,
    const rex_config *config,
    rex_error *err
)
{
    rex_u32 block_count;
    rex_result result;

    if (core == NULL || loop == NULL || spawner == NULL || config == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid core arguments");
        return REX_ERR_INVALID;
    }
    memset(core, 0, sizeof(*core));
    core->loop = loop;
    core->spawner = spawner;
    core->config = *config;
    core->stop_reason = REX_STOP_NONE;
    rex_loop_set_reaper(loop, rex_spawner_reap, spawner);

    if (config->max_open_sessions >= 64U)
        block_count = 256U;
    else
        block_count = config->max_open_sessions * 4U;
    if (block_count < 4U)
        block_count = 4U;

    result = rex_block_pool_init(&core->blocks, 16384U, block_count, err);
    if (result != REX_OK) {
        memset(core, 0, sizeof(*core));
        return result;
    }
    core->started = rex_time_now();
    return REX_OK;
}

void rex_core_shutdown(rex_core *core)
{
    if (core == NULL)
        return;
    rex_block_pool_free(&core->blocks);
    memset(core, 0, sizeof(*core));
}

static void self_test_failed(rex_core *core, rex_result result, const rex_error *err)
{
    rex_log_line line;

    core->stop_reason = REX_STOP_ERROR;
    rex_log_begin(&line, REX_LOG_ERROR, "self_test", "failed");
    rex_log_result(&line, result);
    rex_log_str(&line, "message", (err != NULL) ? err->message : "");
    rex_log_flush(&line);
}

static int self_test_contains(const rex_buf *output, const char *marker)
{
    rex_size length = strlen(marker);
    rex_size index;

    if (output->len < length)
        return 0;
    for (index = 0U; index + length <= output->len; ++index) {
        if (memcmp(output->data + index, marker, length) == 0)
            return 1;
    }
    return 0;
}

rex_result rex_core_self_test(rex_core *core, rex_error *err)
{
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_u64 cursor = 0U;
    char scratch[4096];
    rex_buf output;
    rex_event event;
    rex_result result;
    rex_time deadline;
    const char *port_name;
    const char *shell;

    if (core == NULL || core->loop == NULL || core->spawner == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid self-test core");
        return REX_ERR_INVALID;
    }
    port_name = rex_platform_name();
    if (strcmp(port_name, "fake") == 0) {
        core->stop_reason = REX_STOP_COMPLETED;
        {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_INFO, "self_test", "skipped");
            rex_log_str(&line, "reason", "fake runtime has no spawn");
            rex_log_flush(&line);
        }
        return REX_OK;
    }
    shell = core->config.default_shell[0] != '\0'
                ? core->config.default_shell
                : ((strcmp(port_name, "os2") == 0) ? "cmd.exe" : "/bin/sh");
    memset(&request, 0, sizeof(request));
#if defined(REX_PORT_TEST)
    request.command =
        self_test_command_override != NULL ? self_test_command_override : "echo c89-self-test";
#else
    request.command = "echo c89-self-test";
#endif
    request.shell = shell;
    request.stdin_timeout_ms = 1000U;
    request.spawn_timeout_ms = 10000U;
    result = rex_source_open(&source, core->loop, 1U, sizeof(scratch), err);
    if (result == REX_OK) {
        request.source = source;
        result = rex_spawn(core->spawner, &core->blocks, &request, 1U, &proc, err);
    }
    if (result != REX_OK) {
        rex_source_release(source);
        self_test_failed(core, result, err);
        return result;
    }
    rex_buf_init(&output);
    deadline = rex_time_add(rex_time_now(), rex_duration_ms(10000U));
    for (;;) {
        rex_size copied;
        rex_result got;
        rex_bool has_event = REX_FALSE;

        do {
            copied = rex_source_read(source, cursor, scratch, sizeof(scratch), &view);
            if (copied != 0U) {
                rex_size keep = copied;

                if (keep > 4096U - output.len)
                    keep = 4096U - output.len;
                if (rex_buf_append(&output, scratch, keep, err) != REX_OK) {
                    result = REX_ERR_NOMEM;
                    break;
                }
                cursor += copied;
                result = rex_source_submit(source, cursor);
                if (result != REX_OK)
                    break;
            }
        } while (copied != 0U);
        if (result != REX_OK)
            break;
        if (view.start == REX_START_FAILED) {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_ERROR, "self_test", "command start failed");
            rex_log_result(&line, view.start_result);
            rex_log_uint(&line, "native", view.start_native);
            rex_log_flush(&line);
            result = view.start_result == REX_ERR_TIMEOUT ? REX_ERR_TIMEOUT : REX_ERR_INVALID;
            rex_error_set(err, result, "self-test command did not start");
            break;
        }
        if (view.capture == REX_CAPTURE_FAILED || view.capture == REX_CAPTURE_CANCELLED
            || view.process == REX_PROCESS_WAIT_FAILED) {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_ERROR, "self_test", "source failure details");
            rex_log_uint(&line, "capture", (unsigned long)view.capture);
            rex_log_uint(&line, "process", (unsigned long)view.process);
            rex_log_result(&line, view.result);
            rex_log_uint(&line, "stage", (unsigned long)view.error_stage);
            rex_log_uint(&line, "native", view.native_error);
            rex_log_uint(&line, "next_offset", (unsigned long)view.next_offset);
            rex_log_flush(&line);
            rex_error_set(err, REX_ERR_IO, "self-test source reported an error");
            result = REX_ERR_IO;
            break;
        }
        if (view.capture == REX_CAPTURE_EOF && view.process == REX_PROCESS_EXITED)
            break;
        if (rex_time_reached(rex_time_now(), deadline)) {
            rex_error_set(err, REX_ERR_TIMEOUT, "self-test timed out");
            result = REX_ERR_TIMEOUT;
            break;
        }
        got = rex_loop_wait_event(core->loop, &event, 100U, &has_event);
        if (got != REX_OK) {
            rex_error_set(err, REX_ERR_IO, "self-test event wait failed");
            result = REX_ERR_IO;
            break;
        }
    }
    if (result == REX_OK) {
        if (!self_test_contains(&output, "c89-self-test")) {
            rex_error_set(err, REX_ERR_INVALID, "self-test output marker missing");
            result = REX_ERR_INVALID;
        } else if (view.exit_code != 0 || view.exit_signal != 0) {
            rex_error_set(err, REX_ERR_INVALID, "self-test command failed");
            result = REX_ERR_INVALID;
        }
    }
    if (result != REX_OK) {
        self_test_failed(core, result, err);
        rex_proc_kill(proc);
    } else {
        rex_log_line line;
        core->stop_reason = REX_STOP_COMPLETED;
        rex_log_begin(&line, REX_LOG_INFO, "self_test", "passed");
        rex_log_flush(&line);
    }
    rex_proc_release(proc);
    rex_source_release(source);
    rex_buf_free(&output);
    return result;
}
