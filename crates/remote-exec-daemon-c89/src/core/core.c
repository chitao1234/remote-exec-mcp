#include "rex/rex_core.h"

#include <stdio.h>
#include <string.h>

#include "rex/rex_buf.h"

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
    rex_port *port,
    const rex_config *config,
    rex_error *err
)
{
    rex_u32 block_count;
    rex_result result;

    if (core == NULL || port == NULL || config == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid core arguments");
        return REX_ERR_INVALID;
    }
    memset(core, 0, sizeof(*core));
    core->port = port;
    core->config = *config;
    core->stop_requested = REX_FALSE;
    core->stop_reason = REX_STOP_NONE;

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
    rex_port_set_block_pool(port, &core->blocks);
    core->started_ms = rex_port_now_ms(port);
    return REX_OK;
}

void rex_core_shutdown(rex_core *core)
{
    if (core == NULL)
        return;
    rex_block_pool_free(&core->blocks);
    memset(core, 0, sizeof(*core));
}

void rex_core_request_stop(rex_core *core)
{
    if (core != NULL)
        core->stop_requested = REX_TRUE;
}

static void self_test_failed(rex_core *core, rex_result result, const rex_error *err)
{
    rex_log_line line;

    core->stop_reason = REX_STOP_ERROR;
    rex_log_begin(&line, REX_LOG_ERROR, "self_test", "failed");
    rex_log_result(&line, result);
    rex_log_str(&line, "message", (err != NULL) ? err->message : "");
    rex_log_flush(core->port, &line);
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
    rex_buf output;
    rex_event event;
    rex_result result;
    rex_u64 deadline;
    const char *port_name;
    const char *shell;
    int saw_eof = 0;
    int saw_exit = 0;
    int exit_code = 0;

    if (core == NULL || core->port == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid self-test core");
        return REX_ERR_INVALID;
    }
    port_name = rex_port_name(core->port);
    if (strcmp(port_name, "fake") == 0) {
        core->stop_reason = REX_STOP_COMPLETED;
        {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_INFO, "self_test", "skipped");
            rex_log_str(&line, "reason", "fake port has no spawn");
            rex_log_flush(core->port, &line);
        }
        return REX_OK;
    }
    shell = (strcmp(port_name, "os2") == 0) ? "cmd.exe" : "/bin/sh";
    memset(&request, 0, sizeof(request));
    request.command = "echo c89-self-test";
    request.shell = shell;
    request.stdin_timeout_ms = 1000U;
    request.spawn_timeout_ms = 10000U;
    result = rex_spawn(core->port, &request, 1U, &proc, err);
    if (result != REX_OK) {
        self_test_failed(core, result, err);
        return result;
    }
    rex_buf_init(&output);
    deadline = rex_port_now_ms(core->port) + 10000U;
    for (;;) {
        int got;
        if (saw_eof && saw_exit)
            break;
        got = rex_port_wait_event(core->port, &event, 100U);
        if (got < 0) {
            rex_error_set(err, REX_ERR_IO, "self-test event wait failed");
            result = REX_ERR_IO;
            break;
        }
        if (got == 0) {
            if (rex_port_now_ms(core->port) >= deadline) {
                rex_error_set(err, REX_ERR_TIMEOUT, "self-test timed out");
                result = REX_ERR_TIMEOUT;
                break;
            }
            continue;
        }
        if (event.block != NULL) {
            if (event.type == REX_EVENT_OUTPUT
                && output.len < 4096U
                && rex_buf_append(&output, event.block->data, event.block->len, err)
                    != REX_OK) {
                rex_block_release(&core->blocks, event.block);
                result = REX_ERR_NOMEM;
                break;
            }
            rex_block_release(&core->blocks, event.block);
        }
        if (event.type == REX_EVENT_OUTPUT_EOF)
            saw_eof = 1;
        else if (event.type == REX_EVENT_EXIT) {
            saw_exit = 1;
            exit_code = event.code;
        } else if (event.type == REX_EVENT_ERROR) {
            rex_error_set(err, REX_ERR_IO, "self-test process reported an error");
            result = REX_ERR_IO;
            break;
        }
    }
    if (result == REX_OK) {
        if (!self_test_contains(&output, "c89-self-test")) {
            rex_error_set(err, REX_ERR_INVALID, "self-test output marker missing");
            result = REX_ERR_INVALID;
        } else if (!saw_eof) {
            rex_error_set(err, REX_ERR_INVALID, "self-test output EOF missing");
            result = REX_ERR_INVALID;
        } else if (!saw_exit) {
            rex_error_set(err, REX_ERR_INVALID, "self-test exit event missing");
            result = REX_ERR_INVALID;
        } else if (exit_code != 0) {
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
        rex_log_flush(core->port, &line);
    }
    rex_proc_release(proc);
    rex_buf_free(&output);
    return result;
}
