#include "rex/rex_reverse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(REX_PLATFORM_POSIX)
#include <unistd.h>
#endif

#include "rex/rex_block.h"
#include "rex/rex_buf.h"
#include "rex/rex_envelope.h"
#include "rex/rex_net.h"
#include "rex/rex_runtime.h"
#include "rex/rex_text.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_yamux.h"
#include "rex/rex_transfer.h"
#include "rex/generated/contract.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"
#include "reverse_internal.h"
#include "reverse_exec_internal.h"
#include "reverse_link_internal.h"
#include "reverse_transfer_internal.h"
#include "reverse_file_internal.h"
#include "reverse_transport_internal.h"
#include "reverse_step_internal.h"

rex_view view_of(const void *data, rex_size len)
{
    rex_view view;
    view.data = (const rex_u8 *)data;
    view.len = len;
    return view;
}

rex_str str_of(const char *value)
{
    rex_str text;
    text.data = (char *)value;
    text.len = strlen(value);
    return text;
}

const char *reverse_host_arch(void)
{
#if defined(REX_PLATFORM_OS2)
    return "i386";
#else
    return (sizeof(void *) == 8U) ? "x86_64" : "i386";
#endif
}

const char *reverse_host_platform(void)
{
#if defined(REX_PLATFORM_OS2)
    return "os2";
#elif defined(REX_PLATFORM_LINUX)
    return "linux";
#elif defined(REX_PLATFORM_MACOS)
    return "macos";
#elif defined(REX_PLATFORM_FREEBSD)
    return "freebsd";
#else
    return "posix";
#endif
}

static void fill_hostname(daemon_state *daemon)
{
#if defined(REX_PLATFORM_OS2)
    const char *name = getenv("HOSTNAME");
    if (name != NULL && name[0] != '\0')
        rex_strlcpy(daemon->hostname, name, sizeof(daemon->hostname));
    else
        rex_strlcpy(daemon->hostname, "os2", sizeof(daemon->hostname));
#else
    if (gethostname(daemon->hostname, sizeof(daemon->hostname) - 1U) != 0)
        daemon->hostname[0] = '\0';
    daemon->hostname[sizeof(daemon->hostname) - 1U] = '\0';
    if (daemon->hostname[0] == '\0')
        rex_strlcpy(daemon->hostname, reverse_host_platform(), sizeof(daemon->hostname));
#endif
}

static void make_instance(daemon_state *daemon)
{
    static const char hex[] = "0123456789abcdef";
    static unsigned long counter;
    unsigned long seed;
    unsigned index;
    rex_text text;

    ++counter;
    seed = (unsigned long)rex_time_ms(rex_time_now()) + counter * 2654435761UL;
    for (index = 0U; index < 16U; ++index) {
        seed = seed * 1103515245UL + 12345UL;
        daemon->instance_id.value[index] = (rex_u8)((seed >> 16U) & 0xFFU);
    }
    rex_text_init(&text, daemon->instance_text, sizeof(daemon->instance_text));
    if (!rex_text_append(&text, "inst_"))
        daemon->instance_text[0] = '\0';
    for (index = 0U; index < 16U; ++index) {
        rex_u8 value = daemon->instance_id.value[index];
        if (!rex_text_append_char(&text, hex[value >> 4U])
            || !rex_text_append_char(&text, hex[value & 0x0FU]))
            daemon->instance_text[0] = '\0';
    }
}

/* A lost output stream detaches only its delivery owner. The source and
   process stay alive so a later Resume can continue the same session. */

/* A reply owns its encoded bytes until mux accepts them. Requests have
   already executed; retry delivery, never the operation that produced it. */

void detach_sessions(daemon_state *daemon, rex_time now);
void reattach_owned_sessions(daemon_state *daemon, link_state *link);

/* At idle, wait for the owner that can make progress. Protocol credit
   arrives on the socket; source output arrives through the event loop. This is
   derived work, not another saved credit or wakeup state. */

static rex_result drain_transport(daemon_state *daemon, link_state *link, rex_u32 timeout_ms)
{
    rex_time deadline = rex_time_add(rex_time_now(), rex_duration_ms(timeout_ms));
    rex_error drain_error;

    rex_error_clear(&drain_error);
    while (rex_time_before(rex_time_now(), deadline)) {
        rex_event event;
        rex_bool progress;
        rex_result result = reverse_link_pump(daemon, link, &progress, &drain_error);
        if (result != REX_OK)
            return result;
        if (!progress && reverse_transport_pending(link) == 0U)
            break;
        memset(&event, 0, sizeof(event));
        {
            rex_bool has_event = REX_FALSE;

            result = rex_loop_wait_event(daemon->core->loop, &event, 1U, &has_event);
            if (result != REX_OK)
                return result;
            if (has_event) {
                result = reverse_exec_handle_port_event(daemon, &event, &drain_error);
                if (result != REX_OK)
                    return result;
            }
        }
    }
    return REX_OK;
}

static rex_result wait_backoff(daemon_state *daemon, rex_u32 delay_ms, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_time deadline = rex_time_add(rex_time_now(), rex_duration_ms(delay_ms));

    while (!rex_stop_requested()) {
        rex_time now = rex_time_now();
        rex_u32 wait_ms;
        rex_event event;
        rex_result result;

        if (rex_time_reached(now, deadline))
            return REX_OK;
        result = reverse_exec_process_port_events(daemon, err);
        if (result != REX_OK)
            return result;
        result = reverse_exec_expire_sessions(daemon, now, err);
        if (result != REX_OK)
            return result;
        wait_ms = (rex_u32)REX_MIN(
            rex_duration_value(rex_time_remaining(now, deadline)),
            (rex_u64)REVERSE_WAIT_IDLE
        );
        memset(&event, 0, sizeof(event));
        {
            rex_bool has_event = REX_FALSE;
            rex_result got = rex_loop_wait_event(core->loop, &event, wait_ms, &has_event);

            if (got != REX_OK)
                return got;
            if (has_event) {
                result = reverse_exec_handle_port_event(daemon, &event, err);
                if (result != REX_OK)
                    return result;
            }
        }
    }
    return REX_OK;
}

rex_result
reverse_link_step(daemon_state *daemon, link_state *link, reverse_step *step, rex_error *err)
{
    rex_bool got_input = REX_FALSE;
    rex_bool peer_closed = REX_FALSE;
    rex_bool made_progress = REX_FALSE;
    rex_bool progress;
    rex_time now;
    unsigned processed = 0U;
    rex_result result;

    step->action = REVERSE_STEP_PROGRESS;
    step->wait_ms = 0U;
    if (rex_stop_requested()) {
        step->action = REVERSE_STEP_CLOSED;
        return REX_OK;
    }
    result = reverse_exec_process_port_events(daemon, err);
    if (result != REX_OK)
        return result;
    now = rex_time_now();
    result = reverse_link_expire_timers(daemon, link, now, err);
    if (result != REX_OK)
        return result;
    result = reverse_exec_expire_sessions(daemon, now, err);
    if (result != REX_OK)
        return result;
    result = reverse_link_flush_replies(link, err);
    if (result != REX_OK)
        return result;
    result = reverse_exec_flush_sessions(daemon, &progress, err);
    if (result != REX_OK)
        return result;
    made_progress |= progress;
    result = reverse_file_flush(daemon, link, &progress, err);
    if (result != REX_OK)
        return result;
    made_progress |= progress;
    result = reverse_transfer_flush(daemon, link, &progress, err);
    if (result != REX_OK)
        return result;
    made_progress |= progress;
    result = reverse_link_pump(daemon, link, &progress, err);
    if (result != REX_OK)
        return result;
    made_progress |= progress;
    result = reverse_link_process_yamux_events(daemon, link, &processed, err);
    if (result != REX_OK)
        return result;
    made_progress |= processed != 0U;
    if (processed == REVERSE_EVENT_BUDGET)
        return REX_OK;
    result = reverse_transport_poll(link, 0U, &got_input, &peer_closed, err);
    if (result != REX_OK)
        return result;
    if (peer_closed) {
        step->action = REVERSE_STEP_CLOSED;
        return REX_OK;
    }
    if (got_input)
        return REX_OK;
    result = reverse_link_pump(daemon, link, &progress, err);
    if (result != REX_OK)
        return result;
    made_progress |= progress;
    if (made_progress)
        return REX_OK;
    step->action = reverse_link_needs_socket_input(daemon, link) ? REVERSE_STEP_WAIT_NETWORK
                                                                 : REVERSE_STEP_WAIT_SOURCE;
    step->wait_ms = reverse_link_wait_timeout_ms(daemon, link);
    return REX_OK;
}

static rex_result run_link_loop(daemon_state *daemon, link_state *link, rex_error *err)
{
    for (;;) {
        reverse_step step;
        rex_result result = reverse_link_step(daemon, link, &step, err);
        if (result != REX_OK || step.action == REVERSE_STEP_CLOSED)
            return result;
        if (step.action == REVERSE_STEP_PROGRESS)
            continue;
        if (step.action == REVERSE_STEP_WAIT_NETWORK) {
            rex_bool input;
            rex_bool closed;
            result = reverse_transport_poll(link, step.wait_ms, &input, &closed, err);
            if (result != REX_OK || closed)
                return result;
        } else {
            rex_event event;
            rex_bool has_event = REX_FALSE;
            result = rex_loop_wait_event(daemon->core->loop, &event, step.wait_ms, &has_event);
            if (result == REX_OK && has_event)
                result = reverse_exec_handle_port_event(daemon, &event, err);
            if (result != REX_OK)
                return result;
        }
    }
}

static rex_u32 next_backoff(rex_u32 backoff)
{
    if (backoff >= REVERSE_RECONNECT_MAX_MS / 2U)
        return REVERSE_RECONNECT_MAX_MS;
    return backoff * 2U;
}

static rex_bool stop_result(rex_core *core, rex_result result)
{
    if (result == REX_ERR_INTERRUPTED) {
        core->stop_reason = REX_STOP_SIGNAL;
        return REX_TRUE;
    }
    return REX_FALSE;
}

#if defined(REX_RUNTIME_TEST)
rex_u32 reverse_test_next_backoff(rex_u32 backoff)
{
    return next_backoff(backoff);
}
rex_bool reverse_test_stop_result(rex_core *core, rex_result result)
{
    return stop_result(core, result);
}
#endif

static rex_result run_reverse(rex_core *core, rex_error *err)
{
    daemon_state daemon;
    link_state link;
    rex_result result = REX_OK;
    rex_u32 backoff = REVERSE_RECONNECT_MIN_MS;

    if (core->config.reverse_broker_host[0] == '\0' || core->config.reverse_broker_port == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "reverse broker address is required");
        return REX_ERR_INVALID;
    }
    memset(&daemon, 0, sizeof(daemon));
    result = reverse_exec_runtime_init(&daemon, core, err);
    if (result != REX_OK)
        return result;
    fill_hostname(&daemon);
    make_instance(&daemon);
    reverse_link_init(&link);

    for (;;) {
        if (rex_stop_requested()) {
            core->stop_reason = REX_STOP_SIGNAL;
            break;
        }
        reverse_link_make_connection(&daemon, &link);
        result = reverse_link_connect(&daemon, &link, err);
        if (stop_result(core, result)) {
            result = REX_OK;
            break;
        }
        if (result != REX_OK) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_WARN, "reverse", "link attempt failed");
            rex_log_result(&line, result);
            rex_log_str(&line, "message", (err != NULL) ? err->message : "");
            rex_log_uint(&line, "backoff_ms", backoff);
            rex_log_flush(&line);
            reverse_link_disconnect(&daemon, &link);
            result = wait_backoff(&daemon, backoff, err);
            if (stop_result(core, result)) {
                result = REX_OK;
                break;
            }
            if (result != REX_OK)
                break;
            if (rex_stop_requested()) {
                core->stop_reason = REX_STOP_SIGNAL;
                break;
            }
            backoff = next_backoff(backoff);
            continue;
        }
        reverse_link_set_active(&daemon, &link);
        result = run_link_loop(&daemon, &link, err);
        if (stop_result(core, result)) {
            result = REX_OK;
            break;
        }
        if (reverse_link_is_ready(&link))
            backoff = REVERSE_RECONNECT_MIN_MS;
        if (rex_stop_requested()) {
            core->stop_reason = REX_STOP_SIGNAL;
            break;
        }
        {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_INFO, "reverse", "link lost");
            rex_log_str(
                &line,
                "message",
                result == REX_OK ? "peer closed connection" : ((err != NULL) ? err->message : "")
            );
            rex_log_flush(&line);
        }
        reverse_link_disconnect(&daemon, &link);
        result = wait_backoff(&daemon, backoff, err);
        if (stop_result(core, result)) {
            result = REX_OK;
            break;
        }
        if (result != REX_OK)
            break;
        backoff = next_backoff(backoff);
    }

    if (stop_result(core, result)) {
        result = REX_OK;
    }
    if (result != REX_OK && core->stop_reason == REX_STOP_NONE) {
        rex_log_line line;
        core->stop_reason = REX_STOP_ERROR;
        rex_log_begin(&line, REX_LOG_ERROR, "reverse", "loop failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(&line);
    }
    if (core->stop_reason == REX_STOP_NONE)
        core->stop_reason = REX_STOP_SHUTDOWN;

    if (reverse_link_has_mux(&link)) {
        rex_result drain = drain_transport(&daemon, &link, 200U);

        if (stop_result(core, drain)) {
            drain = REX_OK;
        }
        if (drain != REX_OK) {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_WARN, "reverse", "drain failed");
            rex_log_result(&line, drain);
            rex_log_flush(&line);
            if (result == REX_OK)
                result = drain;
        }
    }
    reverse_exec_runtime_shutdown(&daemon);
    reverse_link_teardown(&link);
    return result;
}

rex_result reverse_direct_process_link(
    daemon_state *daemon,
    link_state *link,
    rex_bool *made_progress,
    rex_bool *lost
)
{
    rex_bool got_input = REX_FALSE;
    rex_bool peer_closed = REX_FALSE;
    rex_bool step_progress;
    unsigned processed = 0U;
    rex_error link_error;
    rex_result result;

    *made_progress = REX_FALSE;
    *lost = REX_FALSE;
    rex_error_clear(&link_error);
    result = reverse_link_pump(daemon, link, &step_progress, &link_error);
    if (result != REX_OK)
        goto failed;
    *made_progress |= step_progress;
    result = reverse_link_process_yamux_events(daemon, link, &processed, &link_error);
    if (result != REX_OK)
        goto failed;
    if (processed != 0U)
        *made_progress = REX_TRUE;
    if (processed == REVERSE_EVENT_BUDGET) {
        *made_progress = REX_TRUE;
        return REX_OK;
    }
    result = reverse_transport_poll(link, 0U, &got_input, &peer_closed, &link_error);
    if (result != REX_OK)
        goto failed;
    if (peer_closed) {
        *lost = REX_TRUE;
        return REX_OK;
    }
    if (got_input) {
        *made_progress = REX_TRUE;
        return REX_OK;
    }
    result = reverse_link_pump(daemon, link, &step_progress, &link_error);
    if (result != REX_OK)
        goto failed;
    *made_progress |= step_progress;
    return REX_OK;

failed: {
    rex_log_line line;

    if (result == REX_ERR_INTERRUPTED) {
        *lost = REX_FALSE;
        return REX_ERR_INTERRUPTED;
    }
    rex_log_begin(&line, REX_LOG_WARN, "direct", "link transport failed");
    rex_log_str(&line, "connection", reverse_link_connection(link));
    rex_log_result(&line, result);
    rex_log_str(&line, "message", link_error.message);
    rex_log_flush(&line);
}
    *lost = REX_TRUE;
    return result;
}

rex_result reverse_process_direct_candidate(daemon_state *daemon, rex_bool *made_progress)
{
    link_state *candidate = daemon->links.candidate;
    rex_bool lost = REX_FALSE;
    rex_result result;

    *made_progress = REX_FALSE;
    if (candidate == NULL)
        return REX_OK;
    result = reverse_direct_process_link(daemon, candidate, made_progress, &lost);
    if (result == REX_ERR_INTERRUPTED)
        return result;
    if (result == REX_OK && !lost)
        return REX_OK;
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "direct", "candidate link lost");
        rex_log_str(&line, "connection", reverse_link_connection(candidate));
        if (result != REX_OK) {
            rex_log_result(&line, result);
            rex_log_str(&line, "message", "candidate protocol or transport failed");
        }
        rex_log_flush(&line);
    }
    reverse_link_disconnect(daemon, candidate);
    return REX_OK;
}

static rex_result run_direct(rex_core *core, rex_error *err)
{
    daemon_state daemon;
    link_state links[2];
    rex_net *listener = NULL;
    rex_u16 bound_port = 0U;
    rex_result result = REX_OK;

    if (core->config.listen_host[0] == '\0' || core->config.listen_port == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "listen_host and listen_port are required");
        return REX_ERR_INVALID;
    }
    memset(&daemon, 0, sizeof(daemon));
    result = reverse_exec_runtime_init(&daemon, core, err);
    if (result != REX_OK)
        return result;
    fill_hostname(&daemon);
    make_instance(&daemon);
    reverse_link_init(&links[0]);
    reverse_link_init(&links[1]);

    result = rex_net_listen(
        core->config.listen_host,
        core->config.listen_port,
        &listener,
        &bound_port,
        err
    );
    if (result != REX_OK) {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_ERROR, "direct", "listen failed");
        rex_log_str(&line, "host", core->config.listen_host);
        rex_log_uint(&line, "port", core->config.listen_port);
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(&line);
        goto done;
    }
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "direct", "listening");
        rex_log_str(&line, "host", core->config.listen_host);
        rex_log_uint(&line, "port", bound_port);
        rex_log_flush(&line);
    }

    for (;;) {
        rex_bool made_progress = REX_FALSE;
        rex_bool step_progress;
        rex_bool lost = REX_FALSE;
        rex_time now;

        if (rex_stop_requested()) {
            core->stop_reason = REX_STOP_SIGNAL;
            break;
        }
        now = rex_time_now();

        {
            unsigned accepted = 0U;

            while (accepted < 4U) {
                rex_net *net = NULL;
                link_state *slot;

                result = rex_net_accept(listener, 0U, &net, err);
                if (result == REX_ERR_TIMEOUT) {
                    result = REX_OK;
                    break;
                }
                if (result == REX_ERR_INTERRUPTED)
                    break;
                if (result == REX_ERR_AGAIN) {
                    rex_log_line line;

                    rex_log_begin(&line, REX_LOG_WARN, "direct", "accepted connection discarded");
                    rex_log_str(&line, "message", (err != NULL) ? err->message : "");
                    rex_log_flush(&line);
                    ++accepted;
                    result = REX_OK;
                    continue;
                }
                if (result != REX_OK) {
                    rex_log_line line;
                    rex_log_begin(&line, REX_LOG_ERROR, "direct", "accept failed");
                    rex_log_str(&line, "message", (err != NULL) ? err->message : "");
                    rex_log_flush(&line);
                    break;
                }
                ++accepted;
                if (daemon.links.candidate != NULL) {
                    rex_log_line line;
                    rex_log_begin(&line, REX_LOG_WARN, "direct", "extra connection closed");
                    rex_log_flush(&line);
                    rex_net_close(net);
                    continue;
                }
                slot = (daemon.links.active == &links[0]) ? &links[1] : &links[0];
                if (!reverse_link_setup_candidate(&daemon, slot, net, now, err))
                    result = REX_OK;
            }
        }
        if (result != REX_OK)
            break;

        result = reverse_exec_process_port_events(&daemon, err);
        if (result != REX_OK)
            break;
        now = rex_time_now();
        result = reverse_link_expire_timers(&daemon, daemon.links.active, now, err);
        if (result != REX_OK)
            break;
        result = reverse_exec_expire_sessions(&daemon, now, err);
        if (result != REX_OK)
            break;
        result = reverse_link_flush_replies(daemon.links.active, err);
        if (result != REX_OK)
            break;
        result = reverse_exec_flush_sessions(&daemon, &step_progress, err);
        if (result != REX_OK)
            break;
        made_progress |= step_progress;
        result = reverse_file_flush(&daemon, daemon.links.active, &step_progress, err);
        if (result != REX_OK)
            break;
        made_progress |= step_progress;
        result = reverse_transfer_flush(&daemon, daemon.links.active, &step_progress, err);
        if (result != REX_OK)
            break;
        made_progress |= step_progress;

        reverse_link_expire_candidate(&daemon, rex_time_now());

        if (daemon.links.active != NULL) {
            link_state *active = daemon.links.active;
            result = reverse_direct_process_link(&daemon, active, &step_progress, &lost);
            if (stop_result(core, result)) {
                result = REX_OK;
                break;
            }
            made_progress |= step_progress;
            if (lost) {
                rex_log_line line;
                rex_log_begin(&line, REX_LOG_INFO, "direct", "active link lost");
                rex_log_str(&line, "connection", reverse_link_connection(active));
                rex_log_flush(&line);
                reverse_link_disconnect(&daemon, active);
            }
        }

        result = reverse_process_direct_candidate(&daemon, &step_progress);
        if (stop_result(core, result)) {
            result = REX_OK;
            break;
        }
        if (result != REX_OK)
            break;
        made_progress |= step_progress;

        if (made_progress)
            continue;
        {
            link_state *waiting = daemon.links.active;

            if (!reverse_link_needs_socket_input(&daemon, waiting))
                waiting = daemon.links.candidate;
            if (reverse_link_needs_socket_input(&daemon, waiting)) {
                rex_bool input;
                rex_bool closed;
                rex_error wait_error;

                rex_error_clear(&wait_error);
                result = reverse_transport_poll(
                    waiting,
                    REVERSE_WAIT_ACTIVE,
                    &input,
                    &closed,
                    &wait_error
                );
                if (result == REX_ERR_INTERRUPTED)
                    break;
                if (result != REX_OK || closed) {
                    rex_log_line line;
                    rex_log_begin(&line, REX_LOG_INFO, "direct", "link lost");
                    rex_log_str(&line, "connection", reverse_link_connection(waiting));
                    rex_log_str(
                        &line,
                        "message",
                        result == REX_OK ? "peer closed connection" : wait_error.message
                    );
                    rex_log_flush(&line);
                    reverse_link_disconnect(&daemon, waiting);
                }
                result = REX_OK;
                continue;
            }
        }
        {
            rex_event event;

            memset(&event, 0, sizeof(event));
            {
                rex_bool has_event = REX_FALSE;
                rex_result got =
                    rex_loop_wait_event(core->loop, &event, REVERSE_WAIT_ACTIVE, &has_event);

                if (got == REX_ERR_INTERRUPTED) {
                    result = REX_OK;
                    break;
                }
                if (got != REX_OK) {
                    result = got;
                    break;
                }
                if (has_event) {
                    result = reverse_exec_handle_port_event(&daemon, &event, err);
                    if (result != REX_OK)
                        break;
                }
            }
        }
    }

    if (stop_result(core, result)) {
        result = REX_OK;
    }
    if (result != REX_OK && core->stop_reason == REX_STOP_NONE) {
        rex_log_line line;
        core->stop_reason = REX_STOP_ERROR;
        rex_log_begin(&line, REX_LOG_ERROR, "direct", "loop failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(&line);
    }
    if (core->stop_reason == REX_STOP_NONE)
        core->stop_reason = REX_STOP_SHUTDOWN;

done:
    if (listener != NULL)
        rex_net_close(listener);
    if (daemon.links.active != NULL && reverse_link_has_mux(daemon.links.active)) {
        rex_result drain = drain_transport(&daemon, daemon.links.active, 200U);

        if (stop_result(core, drain)) {
            drain = REX_OK;
        }
        if (drain != REX_OK) {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_WARN, "direct", "drain failed");
            rex_log_result(&line, drain);
            rex_log_flush(&line);
            if (result == REX_OK)
                result = drain;
        }
    }
    reverse_exec_runtime_shutdown(&daemon);
    reverse_link_teardown(&links[0]);
    reverse_link_teardown(&links[1]);
    return result;
}

rex_result rex_reverse_run(rex_core *core, rex_error *err)
{
    if (core == NULL || core->loop == NULL || core->spawner == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid reverse core");
        return REX_ERR_INVALID;
    }
    if (core->config.daemon_id[0] == '\0' || core->config.target[0] == '\0') {
        rex_error_set(err, REX_ERR_INVALID, "target and daemon_id are required");
        return REX_ERR_INVALID;
    }
    if (core->config.connection_mode == REX_CONNECTION_DIRECT)
        return run_direct(core, err);
    return run_reverse(core, err);
}
