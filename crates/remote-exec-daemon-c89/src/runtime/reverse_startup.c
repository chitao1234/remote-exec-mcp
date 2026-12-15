#include "reverse_startup_internal.h"

#include <string.h>

#include "rex/rex_buf.h"
#include "rex/rex_log.h"
#include "rex/rex_net.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_wire.h"
#include "rex/rex_yamux.h"
#include "reverse_link_internal.h"
#include "reverse_transport_internal.h"
#include "rex/generated/contract.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"

#define STARTUP_IDLE 0U
#define STARTUP_CONNECTING 1U
#define STARTUP_SENDING 2U
#define STARTUP_WAITING 3U

static rex_u32 remaining_ms(rex_time deadline)
{
    return rex_duration_timeout_ms(rex_time_remaining(rex_time_now(), deadline));
}

static rex_u32 next_backoff(rex_u32 backoff)
{
    if (backoff >= REVERSE_RECONNECT_MAX_MS / 2U)
        return REVERSE_RECONNECT_MAX_MS;
    return backoff * 2U;
}

rex_u32 reverse_startup_next_backoff(rex_u32 backoff)
{
    return next_backoff(backoff);
}

static void schedule_retry(reverse_startup *startup)
{
    startup->phase = STARTUP_IDLE;
    startup->retry_ms = startup->backoff_ms;
    startup->retry_at = rex_time_add(rex_time_now(), rex_duration_ms(startup->retry_ms));
    startup->backoff_ms = next_backoff(startup->backoff_ms);
}

void reverse_startup_schedule_retry(reverse_startup *startup)
{
    if (startup != NULL)
        schedule_retry(startup);
}

static void startup_fail(reverse_startup *startup, rex_result result, const char *message)
{
    if (startup->net != NULL) {
        rex_net_close(startup->net);
        startup->net = NULL;
    }
    startup->last_result = result;
    rex_error_set(
        &startup->last_error,
        result,
        (message != NULL && message[0] != '\0') ? message : "link start failed"
    );
    rex_buf_free(&startup->registration);
    rex_buf_init(&startup->registration);
    rex_buf_free(&startup->ack);
    rex_buf_init(&startup->ack);
    startup->sent = 0U;
    schedule_retry(startup);
}

static void log_connecting(daemon_state *daemon)
{
    rex_log_line line;

    rex_log_begin(&line, REX_LOG_INFO, "reverse", "connecting");
    rex_log_str(&line, "broker", daemon->core->config.reverse_broker_host);
    rex_log_uint(&line, "port", daemon->core->config.reverse_broker_port);
    rex_log_str(&line, "target", daemon->core->config.target);
    rex_log_flush(&line);
}

static void log_connected(void)
{
    rex_log_line line;

    rex_log_begin(&line, REX_LOG_INFO, "reverse", "connected");
    rex_log_flush(&line);
}

static void log_registered(daemon_state *daemon)
{
    rex_log_line line;

    rex_log_begin(&line, REX_LOG_INFO, "reverse", "registered");
    rex_log_str(&line, "target", daemon->core->config.target);
    rex_log_str(&line, "instance", daemon->instance_text);
    rex_log_flush(&line);
}

static rex_result build_registration(daemon_state *daemon, rex_buf *out, rex_error *err)
{
    rex_wire_ReverseRegistration registration;
    rex_buf tlv;
    rex_u8 length[4];
    rex_u8 major[2];
    rex_result result;

    rex_buf_clear(out);
    memset(&registration, 0, sizeof(registration));
    registration.target = str_of(
        daemon->core->config.reverse_route[0] != '\0' ? daemon->core->config.reverse_route
                                                      : daemon->core->config.target
    );
    registration.daemon_instance_id = str_of(daemon->instance_text);
    rex_buf_init(&tlv);
    result = rex_wire_ReverseRegistration_write(&tlv, &registration, 0U, err);
    if (result == REX_OK)
        result = rex_buf_append(out, REX_PROTOCOL_MAGIC, 8U, err);
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    major[1] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    if (result == REX_OK)
        result = rex_buf_append(out, major, 2U, err);
    rex_write_be32(length, (rex_u32)tlv.len);
    if (result == REX_OK)
        result = rex_buf_append(out, length, 4U, err);
    if (result == REX_OK)
        result = rex_buf_append(out, tlv.data, tlv.len, err);
    rex_buf_free(&tlv);
    return result;
}

/* 0 = more bytes, 1 = accepted, -1 = rejected. */
static int parse_ack(reverse_startup *startup, link_state *link, rex_error *err)
{
    rex_u32 length;
    rex_wire_ReverseRegistrationAck ack;
    rex_result result;

    if (startup->ack.len < 10U)
        return 0;
    if (memcmp(startup->ack.data, REX_PROTOCOL_MAGIC, 8U) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "invalid reverse ack preface");
        return -1;
    }
    if (startup->ack.len < 14U)
        return 0;
    length = rex_read_be32(startup->ack.data + 10U);
    if ((rex_u64)length > REX_LIMIT_MAX_REVERSE_REGISTRATION_BYTES) {
        rex_error_set(err, REX_ERR_INVALID, "reverse ack exceeds the size limit");
        return -1;
    }
    if (startup->ack.len < (rex_size)14U + length)
        return 0;
    rex_arena_reset(&link->arena);
    memset(&ack, 0, sizeof(ack));
    result = rex_wire_ReverseRegistrationAck_decode(
        view_of(startup->ack.data + 14U, (rex_size)length),
        &ack,
        &link->arena,
        0U,
        err
    );
    rex_arena_reset(&link->arena);
    if (result != REX_OK) {
        rex_error_set(err, REX_ERR_INVALID, "invalid reverse ack payload");
        return -1;
    }
    if (!ack.accepted) {
        rex_error_set(err, REX_ERR_INVALID, "reverse registration was rejected");
        return -1;
    }
    return 1;
}

static rex_result start_attempt(
    reverse_startup *startup,
    daemon_state *daemon,
    link_state *link,
    startup_step *step,
    rex_error *err
)
{
    rex_result result;

    startup->retry_at = rex_time_from_ms(0U);
    result = reverse_link_make_connection(daemon, link, err);
    if (result != REX_OK) {
        startup_fail(startup, result, err != NULL ? err->message : NULL);
        step->action = STARTUP_STEP_FAILED;
        return REX_OK;
    }
    log_connecting(daemon);
    result = rex_net_connect_begin(
        daemon->core->config.reverse_broker_host,
        daemon->core->config.reverse_broker_port,
        &startup->net,
        err
    );
    if (result != REX_OK) {
        startup_fail(startup, result, err != NULL ? err->message : NULL);
        step->action = STARTUP_STEP_FAILED;
        return REX_OK;
    }
    startup->phase = STARTUP_CONNECTING;
    startup->sent = 0U;
    startup->deadline = rex_time_add(rex_time_now(), rex_duration_ms(REVERSE_CONNECT_TIMEOUT_MS));
    step->action = STARTUP_STEP_PROGRESS;
    return REX_OK;
}

static rex_result send_registration(
    reverse_startup *startup,
    daemon_state *daemon,
    link_state *link,
    startup_step *step,
    rex_error *err
)
{
    rex_size sent = 0U;
    rex_result result;

    if (startup->sent == 0U) {
        result = build_registration(daemon, &startup->registration, err);
        if (result != REX_OK) {
            startup_fail(startup, result, err != NULL ? err->message : NULL);
            step->action = STARTUP_STEP_FAILED;
            return REX_OK;
        }
        link->handshake_deadline = startup->deadline;
    }
    result = rex_net_send_partial(
        startup->net,
        startup->registration.data + startup->sent,
        startup->registration.len - startup->sent,
        &sent,
        err
    );
    if (result == REX_ERR_AGAIN) {
        rex_u32 wait = remaining_ms(startup->deadline);

        if (wait == 0U) {
            startup_fail(startup, REX_ERR_TIMEOUT, "reverse registration timed out");
            step->action = STARTUP_STEP_FAILED;
        } else {
            step->action = STARTUP_STEP_WAIT_WRITABLE;
            step->wait_ms = wait < REVERSE_WAIT_ACTIVE ? wait : REVERSE_WAIT_ACTIVE;
        }
        return REX_OK;
    }
    if (result != REX_OK) {
        startup_fail(startup, result, err != NULL ? err->message : NULL);
        step->action = STARTUP_STEP_FAILED;
        return REX_OK;
    }
    if (sent == 0U) {
        startup_fail(startup, REX_ERR_CLOSED, "reverse registration send closed");
        step->action = STARTUP_STEP_FAILED;
        return REX_OK;
    }
    startup->sent += sent;
    if (startup->sent < startup->registration.len) {
        step->action = STARTUP_STEP_PROGRESS;
        return REX_OK;
    }
    startup->phase = STARTUP_WAITING;
    step->action = STARTUP_STEP_PROGRESS;
    return REX_OK;
}

static rex_result wait_ack(
    reverse_startup *startup,
    daemon_state *daemon,
    link_state *link,
    startup_step *step,
    rex_error *err
)
{
    rex_u8 scratch[512];
    rex_size got = 0U;
    rex_result result;
    int status;

    result = rex_net_recv(startup->net, scratch, sizeof(scratch), &got, 0U, err);
    if (result == REX_ERR_TIMEOUT) {
        rex_u32 wait = remaining_ms(startup->deadline);

        if (wait == 0U) {
            startup_fail(startup, REX_ERR_TIMEOUT, "reverse registration timed out");
            step->action = STARTUP_STEP_FAILED;
        } else {
            step->action = STARTUP_STEP_WAIT_READABLE;
            step->wait_ms = wait < REVERSE_WAIT_ACTIVE ? wait : REVERSE_WAIT_ACTIVE;
        }
        return REX_OK;
    }
    if (result != REX_OK) {
        startup_fail(startup, result, err != NULL ? err->message : NULL);
        step->action = STARTUP_STEP_FAILED;
        return REX_OK;
    }
    if (got == 0U) {
        startup_fail(startup, REX_ERR_CLOSED, "reverse connection closed during registration");
        step->action = STARTUP_STEP_FAILED;
        return REX_OK;
    }
    result = rex_buf_append(&startup->ack, scratch, got, err);
    if (result != REX_OK) {
        startup_fail(startup, result, err != NULL ? err->message : NULL);
        step->action = STARTUP_STEP_FAILED;
        return REX_OK;
    }
    status = parse_ack(startup, link, err);
    if (status < 0) {
        startup_fail(startup, REX_ERR_INVALID, err != NULL ? err->message : NULL);
        step->action = STARTUP_STEP_FAILED;
        return REX_OK;
    }
    if (status == 0) {
        step->action = STARTUP_STEP_PROGRESS;
        return REX_OK;
    }
    link->mux = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, err);
    if (link->mux == NULL) {
        startup_fail(startup, REX_ERR_NOMEM, "yamux allocation failed");
        step->action = STARTUP_STEP_FAILED;
        return REX_OK;
    }
    reverse_transport_set_net(link, startup->net);
    startup->net = NULL;
    rex_buf_free(&startup->registration);
    rex_buf_init(&startup->registration);
    rex_buf_free(&startup->ack);
    rex_buf_init(&startup->ack);
    startup->phase = STARTUP_IDLE;
    startup->backoff_ms = REVERSE_RECONNECT_MIN_MS;
    startup->last_result = REX_OK;
    log_registered(daemon);
    step->action = STARTUP_STEP_READY;
    return REX_OK;
}

void reverse_startup_init(reverse_startup *startup)
{
    memset(startup, 0, sizeof(*startup));
    rex_buf_init(&startup->registration);
    rex_buf_init(&startup->ack);
    startup->backoff_ms = REVERSE_RECONNECT_MIN_MS;
}

void reverse_startup_free(reverse_startup *startup)
{
    if (startup == NULL)
        return;
    if (startup->net != NULL)
        rex_net_close(startup->net);
    rex_buf_free(&startup->registration);
    rex_buf_free(&startup->ack);
    memset(startup, 0, sizeof(*startup));
}

rex_result reverse_startup_step(
    reverse_startup *startup,
    daemon_state *daemon,
    link_state *link,
    startup_step *step,
    rex_error *err
)
{
    rex_result result;

    if (startup == NULL || daemon == NULL || link == NULL || step == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid startup step");
        return REX_ERR_INVALID;
    }
    step->wait_ms = 0U;
    if (startup->phase == STARTUP_IDLE) {
        rex_u32 wait;

        if (!rex_time_is_unset(startup->retry_at)) {
            wait = remaining_ms(startup->retry_at);
            if (wait != 0U) {
                step->action = STARTUP_STEP_WAIT_TIMER;
                step->wait_ms = wait;
                return REX_OK;
            }
        }
        return start_attempt(startup, daemon, link, step, err);
    }
    if (startup->phase == STARTUP_CONNECTING) {
        rex_bool ready = REX_FALSE;

        result = rex_net_connect_finish(startup->net, &ready, err);
        if (result != REX_OK) {
            startup_fail(startup, result, err != NULL ? err->message : NULL);
            step->action = STARTUP_STEP_FAILED;
            return REX_OK;
        }
        if (ready) {
            log_connected();
            startup->phase = STARTUP_SENDING;
            startup->sent = 0U;
            startup->deadline =
                rex_time_add(rex_time_now(), rex_duration_ms(REVERSE_HANDSHAKE_TIMEOUT_MS));
            step->action = STARTUP_STEP_PROGRESS;
            return REX_OK;
        }
        {
            rex_u32 wait = remaining_ms(startup->deadline);

            if (wait == 0U) {
                startup_fail(startup, REX_ERR_TIMEOUT, "socket connect timed out");
                step->action = STARTUP_STEP_FAILED;
            } else {
                step->action = STARTUP_STEP_WAIT_WRITABLE;
                step->wait_ms = wait < REVERSE_WAIT_ACTIVE ? wait : REVERSE_WAIT_ACTIVE;
            }
        }
        return REX_OK;
    }
    if (startup->phase == STARTUP_SENDING)
        return send_registration(startup, daemon, link, step, err);
    return wait_ack(startup, daemon, link, step, err);
}
