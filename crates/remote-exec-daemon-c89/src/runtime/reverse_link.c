
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_block.h"
#include "rex/rex_buf.h"
#include "rex/rex_build_version.h"
#include "rex/rex_envelope.h"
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

rex_result
reverse_link_pump(daemon_state *daemon, link_state *link, rex_bool *made_progress, rex_error *err)
{
    rex_bool step_progress;
    rex_result result;

    /* Only socket progress warrants another transport turn. Queued output
       on a blocked socket must reach the wait. */
    *made_progress = REX_FALSE;
    result = reverse_transport_flush(daemon, link, &step_progress, err);
    if (result != REX_OK)
        return result;
    *made_progress |= step_progress;
    result = reverse_link_flush_control_reply(daemon, link, err);
    if (result != REX_OK)
        return result;
    result = reverse_link_process_control(daemon, link, err);
    if (result != REX_OK)
        return result;
    result = reverse_transport_flush(daemon, link, &step_progress, err);
    if (result == REX_OK)
        *made_progress |= step_progress;
    return result;
}

static const char *active_connection_id(const daemon_state *daemon)
{
    return (daemon->links.active != NULL) ? daemon->links.active->connection : "";
}

static rex_bool str_equal(rex_str value, const char *expected)
{
    rex_size length = strlen(expected);
    return value.len == length && (length == 0U || memcmp(value.data, expected, length) == 0);
}

void reverse_link_make_connection(daemon_state *daemon, link_state *link)
{
    static unsigned long counter;
    unsigned long seed;
    rex_text text;

    REX_UNUSED(daemon);
    ++counter;
    seed = (unsigned long)rex_time_ms(rex_time_now()) + counter;
    rex_text_init(&text, link->connection, sizeof(link->connection));
    if (!rex_text_append(&text, "c89-conn-")
        || !rex_text_append_ulong_padded(&text, (seed ^ 0x5A5AUL) % 10000000UL, 7U))
        link->connection[0] = '\0';
}

exec_stream *find_stream(link_state *link, rex_u32 id)
{
    unsigned index;

    if (link == NULL || id == 0U)
        return NULL;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (link->streams[index].id == id)
            return &link->streams[index];
    }
    return NULL;
}

static exec_stream *open_stream(link_state *link, rex_u32 id)
{
    unsigned index;

    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];
        if (stream->id == 0U) {
            stream->id = id;
            stream->role = REVERSE_STREAM_UNKNOWN;
            rex_buf_init(&stream->input);
            return stream;
        }
    }
    return NULL;
}

void clear_stream(exec_stream *stream)
{
    if (stream == NULL)
        return;
    reverse_file_release(stream);
    rex_buf_free(&stream->input);
    rex_buf_init(&stream->input);
    stream->id = 0U;
    stream->content_bytes = 0U;
    stream->received = 0U;
    stream->interrupt_len = 0U;
    stream->input_rejected = 0;
    stream->deadline = rex_time_from_ms(0U);
    stream->session = NULL;
}

void reverse_link_clear_stream(link_state *link, exec_stream *stream)
{
    REX_UNUSED(link);
    clear_stream(stream);
}

rex_result reverse_link_finish_stream(link_state *link, rex_u32 stream_id, rex_error *err)
{
    if (link == NULL || link->mux == NULL) {
        rex_error_set(err, REX_ERR_CLOSED, "link is closed");
        return REX_ERR_CLOSED;
    }
    return rex_yamux_finish_stream(link->mux, stream_id, err);
}

void reverse_link_attach_exec(exec_stream *stream, exec_session *session, rex_time deadline)
{
    stream->role = REVERSE_STREAM_EXEC;
    stream->session = session;
    stream->deadline = deadline;
}

void reverse_link_begin_request(exec_stream *stream)
{
    stream->role = REVERSE_STREAM_REQUEST;
    stream->session = NULL;
}

void reverse_link_wait_release(exec_stream *stream, exec_session *session)
{
    stream->role = REVERSE_STREAM_RELEASE_WAIT;
    stream->session = session;
}

void reverse_link_begin_input(
    exec_stream *stream,
    exec_session *session,
    rex_time deadline,
    rex_u64 content_bytes
)
{
    stream->role = REVERSE_STREAM_INPUT;
    stream->session = session;
    stream->deadline = deadline;
    stream->content_bytes = content_bytes;
    stream->received = 0U;
    stream->interrupt_len = 0U;
    stream->input_rejected = 0;
}

void reverse_link_reject_input(exec_stream *stream)
{
    stream->input_rejected = 1;
}

static void link_mark_transfer(exec_stream *stream, rex_time deadline)
{
    stream->role = REVERSE_STREAM_TRANSFER;
    stream->deadline = deadline;
}

rex_result
reverse_link_attach_transfer(link_state *link, rex_u32 stream_id, rex_time deadline, rex_error *err)
{
    exec_stream *stream = find_stream(link, stream_id);

    if (stream == NULL) {
        rex_error_set(err, REX_ERR_INTERNAL, "transfer stream disappeared during open");
        return REX_ERR_INTERNAL;
    }
    link_mark_transfer(stream, deadline);
    return REX_OK;
}

rex_buf *reverse_link_stream_input(link_state *link, rex_u32 stream_id)
{
    exec_stream *stream = find_stream(link, stream_id);

    return stream != NULL ? &stream->input : NULL;
}

void reverse_link_clear_session_streams(link_state *link, exec_session *session)
{
    unsigned index;

    if (link == NULL || session == NULL)
        return;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];

        if (stream->id == 0U || stream->session != session)
            continue;
        if (link->mux != NULL) {
            rex_result reset = rex_yamux_reset_stream(link->mux, stream->id, NULL);

            if (reset != REX_OK && reset != REX_ERR_CLOSED) {
                rex_log_line line;

                rex_log_begin(&line, REX_LOG_WARN, "reverse", "stream reset failed");
                rex_log_uint(&line, "stream", stream->id);
                rex_log_result(&line, reset);
                rex_log_flush(&line);
            }
        }
        clear_stream(stream);
    }
}

void reverse_link_clear_transfer_stream(link_state *link, rex_u32 stream_id)
{
    exec_stream *stream = find_stream(link, stream_id);

    if (stream != NULL && stream->role == REVERSE_STREAM_TRANSFER)
        clear_stream(stream);
}

int reverse_link_has_pending_replies(const link_state *link)
{
    unsigned index;

    if (link == NULL)
        return 0;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        if (link->streams[index].id != 0U && link->streams[index].role == REVERSE_STREAM_REPLY)
            return 1;
    }
    return 0;
}

void reverse_link_detach_release_waiters(
    link_state *link,
    exec_session *session,
    exec_stream **waiters,
    unsigned capacity,
    unsigned *count
)
{
    unsigned index;

    *count = 0U;
    if (link == NULL)
        return;
    for (index = 0U; index < REVERSE_MAX_STREAMS && *count < capacity; ++index) {
        exec_stream *stream = &link->streams[index];

        if (stream->id == 0U || stream->role != REVERSE_STREAM_RELEASE_WAIT
            || stream->session != session)
            continue;
        stream->session = NULL;
        waiters[(*count)++] = stream;
    }
}

static int broker_allowed(const rex_config *config, rex_str broker_id)
{
    const char *list = config->allowed_brokers;

    if (config->expected_broker_id[0] != '\0' && !str_equal(broker_id, config->expected_broker_id))
        return 0;
    if (!config->allowed_brokers_set)
        return 1;
    if (list[0] == '\0')
        return 0;
    while (*list != '\0') {
        const char *end;
        rex_size length;

        while (*list == ' ' || *list == '\t' || *list == ',')
            ++list;
        end = list;
        while (*end != '\0' && *end != ',')
            ++end;
        while (end > list && (end[-1] == ' ' || end[-1] == '\t'))
            --end;
        length = (rex_size)(end - list);
        if (length == broker_id.len && (length == 0U || memcmp(list, broker_id.data, length) == 0))
            return 1;
        list = end;
        while (*list == ' ' || *list == '\t')
            ++list;
        if (*list == ',')
            ++list;
    }
    return 0;
}

#if defined(REX_RUNTIME_TEST)
int reverse_test_broker_allowed(const rex_config *config, rex_str id)
{
    return broker_allowed(config, id);
}
#endif

rex_result reverse_link_begin_message(rex_buf *body, rex_size size, rex_error *err)
{
    /* Leave space for envelope framing and a contiguous yamux header. */
    rex_size prefix = 11U + REX_YAMUX_HEADER_LEN;
    rex_result result;

    rex_buf_init(body);
    if (size > REX_SIZE_MAX - prefix) {
        rex_error_set(err, REX_ERR_NOMEM, "message capacity overflow");
        return REX_ERR_NOMEM;
    }
    result = rex_buf_reserve(body, size + prefix, err);
    if (result == REX_OK)
        body->data += prefix;
    return result;
}

rex_result reverse_link_send_message(
    link_state *link,
    rex_u32 stream_id,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
)
{
    rex_size body_len = body->len;
    rex_result result = rex_envelope_wrap(body, kind, err);

    if (result != REX_OK)
        return result;
    result = rex_yamux_write_stream_owned(link->mux, stream_id, body, err);
    /* Unaccepted messages remain caller-owned as a body, ready to retry. */
    if (result != REX_OK)
        rex_buf_consume(body, body->len - body_len);
    return result;
}

rex_result reverse_link_send_payload(
    link_state *link,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
)
{
    rex_buf body;
    rex_result result = reverse_link_begin_message(&body, len, err);

    if (result == REX_OK)
        result = rex_buf_append(&body, data, len, err);
    if (result == REX_OK)
        result = reverse_link_send_message(link, stream_id, kind, &body, err);
    rex_buf_free(&body);
    return result;
}

rex_u32 reverse_link_output_capacity(const link_state *link, rex_u32 stream_id)
{
    return rex_yamux_stream_write_capacity(link->mux, stream_id);
}

int reverse_link_has_mux(const link_state *link)
{
    return link != NULL && link->mux != NULL;
}

rex_bool reverse_link_is_ready(const link_state *link)
{
    return link != NULL && link->state == REVERSE_DONE;
}

const char *reverse_link_connection(const link_state *link)
{
    return (link != NULL) ? link->connection : "";
}

int reverse_link_stream_is_open(const link_state *link, rex_u32 stream_id)
{
    return reverse_link_has_mux(link) && stream_id != 0U
           && rex_yamux_has_stream(link->mux, stream_id);
}

rex_u32 reverse_link_stream_send_window(const link_state *link, rex_u32 stream_id)
{
    if (!reverse_link_stream_is_open(link, stream_id))
        return 0U;
    return rex_yamux_send_window(link->mux, stream_id);
}

rex_result reverse_link_reset_stream_id(link_state *link, rex_u32 stream_id, rex_error *err)
{
    if (!reverse_link_has_mux(link) || stream_id == 0U) {
        rex_error_set(err, REX_ERR_CLOSED, "link stream is closed");
        return REX_ERR_CLOSED;
    }
    return rex_yamux_reset_stream(link->mux, stream_id, err);
}

static rex_result flush_reply(link_state *link, exec_stream *stream, rex_error *err)
{
    rex_result result;

    if (!rex_yamux_has_stream(link->mux, stream->id)) {
        clear_stream(stream);
        return REX_OK;
    }
    result = rex_yamux_write_stream_owned(link->mux, stream->id, &stream->input, err);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result != REX_OK)
        return result;
    result = rex_yamux_finish_stream(link->mux, stream->id, err);
    clear_stream(stream);
    return result;
}

rex_result finish_reply_body(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
)
{
    rex_result result = rex_envelope_wrap(body, kind, err);

    if (result != REX_OK)
        return result;
    /* The handler has finished reading the request. Reuse its buffer slot
       for the reply; process_stream_input must not consume it as input. */
    rex_buf_free(&stream->input);
    stream->input = *body;
    rex_buf_init(body);
    stream->role = REVERSE_STREAM_REPLY;
    stream->session = NULL;
    stream->deadline = rex_time_add(
        rex_time_now(),
        rex_duration_ms((rex_u64)(daemon->core->config.request_timeout_ms))
    );
    return flush_reply(link, stream, err);
}

rex_result reverse_link_flush_replies(link_state *link, rex_error *err)
{
    unsigned index;

    if (link == NULL)
        return REX_OK;
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];
        if (stream->id != 0U && stream->role == REVERSE_STREAM_REPLY) {
            rex_result result = flush_reply(link, stream, err);
            if (result != REX_OK)
                return result;
        }
    }
    return REX_OK;
}

rex_result finish_stream_error(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    const char *kind,
    const char *code,
    const char *message,
    rex_error *err
)
{
    rex_wire_ErrorReply error;
    rex_buf body;
    rex_result result;
    const rex_error_spec *spec = rex_error_spec_by_wire(code);

    memset(&error, 0, sizeof(error));
    /* The generated spec is the authority for known wire codes. The caller
       kind is only a fallback for codes the contract does not define. */
    error.kind = str_of(spec != NULL ? rex_error_kind_name(spec->kind) : kind);
    error.code = str_of(code);
    error.message = str_of(message);
    error.retryable = spec != NULL ? spec->retryable : REX_FALSE;
    rex_buf_init(&body);
    result = rex_wire_ErrorReply_write(&body, &error, link->protocol_minor, err);
    if (result == REX_OK)
        result = finish_reply_body(daemon, link, stream, REX_MSG_ERROR, &body, err);
    rex_buf_free(&body);
    return result;
}

rex_result reverse_link_finish_stream_error(
    daemon_state *daemon,
    link_state *link,
    rex_u32 stream_id,
    const char *kind,
    const char *code,
    const char *message,
    rex_error *err
)
{
    exec_stream *stream = find_stream(link, stream_id);

    if (stream == NULL) {
        rex_error_set(err, REX_ERR_INTERNAL, "error reply stream no longer exists");
        return REX_ERR_INTERNAL;
    }
    return finish_stream_error(daemon, link, stream, kind, code, message, err);
}

static rex_result
build_welcome(daemon_state *daemon, link_state *link, rex_buf *body, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_wire_Welcome welcome;
    rex_buf tlv;
    rex_result result;
    rex_u8 major[2];

    memset(&welcome, 0, sizeof(welcome));
    welcome.protocol_minor = link->protocol_minor;
    welcome.daemon_id = str_of(core->config.daemon_id);
    welcome.instance_id = daemon->instance_id;
    welcome.connection_id = str_of(link->connection);

    welcome.metadata.exec_yield_policy.exec_command.default_ms = 10000U;
    welcome.metadata.exec_yield_policy.exec_command.min_ms = 250U;
    welcome.metadata.exec_yield_policy.exec_command.max_ms = 30000U;
    welcome.metadata.exec_yield_policy.write_stdin_poll.default_ms = 5000U;
    welcome.metadata.exec_yield_policy.write_stdin_poll.min_ms = 5000U;
    welcome.metadata.exec_yield_policy.write_stdin_poll.max_ms = 300000U;
    welcome.metadata.exec_yield_policy.write_stdin_input.default_ms = 250U;
    welcome.metadata.exec_yield_policy.write_stdin_input.min_ms = 250U;
    welcome.metadata.exec_yield_policy.write_stdin_input.max_ms = 30000U;
    welcome.metadata.target = str_of(core->config.target);
    welcome.metadata.daemon_id = str_of(core->config.daemon_id);
    welcome.metadata.daemon_instance_id = str_of(daemon->instance_text);
    welcome.metadata.identity.daemon_version = str_of(REX_BUILD_VERSION);
    welcome.metadata.identity.hostname = str_of(daemon->hostname);
    welcome.metadata.identity.platform = str_of(reverse_host_platform());
    welcome.metadata.identity.arch = str_of(reverse_host_arch());
    welcome.metadata.capabilities.supports_exec = REX_TRUE;
    welcome.metadata.capabilities.supports_apply_patch = REX_FALSE;
    welcome.metadata.capabilities.supports_pty = REX_FALSE;
    welcome.metadata.capabilities.supports_port_forward = REX_FALSE;
    welcome.metadata.capabilities.supports_file_tools = REX_TRUE;
    welcome.metadata.capabilities.has_supports_transfer = REX_TRUE;
    welcome.metadata.capabilities.supports_transfer = REX_TRUE;
    welcome.metadata.supports_image_read = REX_FALSE;
    welcome.metadata.supports_transcript_sink = REX_FALSE;
    welcome.metadata.supports_transfer_compression = REX_FALSE;

    rex_buf_init(&tlv);
    result = rex_wire_Welcome_write(&tlv, &welcome, link->protocol_minor, err);
    if (result != REX_OK) {
        rex_buf_free(&tlv);
        return result;
    }
    rex_buf_init(body);
    result = rex_buf_append(body, REX_PROTOCOL_MAGIC, 8U, err);
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    major[1] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    if (result == REX_OK)
        result = rex_buf_append(body, major, 2U, err);
    if (result == REX_OK)
        result = rex_buf_append(body, tlv.data, tlv.len, err);
    rex_buf_free(&tlv);
    if (result != REX_OK)
        rex_buf_free(body);
    return result;
}

rex_result reverse_link_send_registration(
    daemon_state *daemon,
    link_state *link,
    rex_time deadline,
    rex_error *err
)
{
    rex_core *core = daemon->core;
    rex_wire_ReverseRegistration registration;
    rex_buf tlv;
    rex_buf out;
    rex_u8 length[4];
    rex_u8 major[2];
    rex_result result;

    memset(&registration, 0, sizeof(registration));
    registration.target = str_of(core->config.target);
    registration.daemon_instance_id = str_of(daemon->instance_text);
    rex_buf_init(&tlv);
    result = rex_wire_ReverseRegistration_write(&tlv, &registration, 0U, err);
    if (result != REX_OK) {
        rex_buf_free(&tlv);
        return result;
    }
    rex_buf_init(&out);
    result = rex_buf_append(&out, REX_PROTOCOL_MAGIC, 8U, err);
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    major[1] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    if (result == REX_OK)
        result = rex_buf_append(&out, major, 2U, err);
    rex_write_be32(length, (rex_u32)tlv.len);
    if (result == REX_OK)
        result = rex_buf_append(&out, length, 4U, err);
    if (result == REX_OK)
        result = rex_buf_append(&out, tlv.data, tlv.len, err);
    rex_buf_free(&tlv);
    if (result == REX_OK)
        result = reverse_transport_send_all(
            link,
            out.data,
            out.len,
            deadline,
            "reverse registration timed out",
            err
        );
    rex_buf_free(&out);
    return result;
}

rex_result reverse_link_recv_registration_ack(
    daemon_state *daemon,
    link_state *link,
    rex_time deadline,
    rex_error *err
)
{
    rex_u8 preface[10] = {0};
    rex_u8 length_bytes[4];
    rex_u8 *payload;
    rex_u32 length;
    rex_u16 major;
    rex_wire_ReverseRegistrationAck ack;
    rex_result result;

    REX_UNUSED(daemon);
    result = reverse_transport_recv_exact(link, preface, sizeof(preface), deadline, err);
    if (result != REX_OK)
        return result;
    if (memcmp(preface, REX_PROTOCOL_MAGIC, 8U) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "invalid reverse ack preface");
        return REX_ERR_INVALID;
    }
    major = (rex_u16)preface[8] | (rex_u16)((rex_u16)preface[9] << 8U);
    if (major != REX_PROTOCOL_MAJOR) {
        rex_error_set(err, REX_ERR_INVALID, "unsupported reverse ack major");
        return REX_ERR_INVALID;
    }
    result = reverse_transport_recv_exact(link, length_bytes, sizeof(length_bytes), deadline, err);
    if (result != REX_OK)
        return result;
    length = rex_read_be32(length_bytes);
    if ((rex_u64)length > REX_LIMIT_MAX_REVERSE_REGISTRATION_BYTES) {
        rex_error_set(err, REX_ERR_INVALID, "reverse ack exceeds the size limit");
        return REX_ERR_INVALID;
    }
    payload = (rex_u8 *)malloc((rex_size)length);
    if (payload == NULL && length != 0U) {
        rex_error_set(err, REX_ERR_NOMEM, "reverse ack allocation failed");
        return REX_ERR_NOMEM;
    }
    result = reverse_transport_recv_exact(link, payload, (rex_size)length, deadline, err);
    if (result == REX_OK) {
        rex_arena_reset(&link->arena);
        memset(&ack, 0, sizeof(ack));
        result = rex_wire_ReverseRegistrationAck_decode(
            view_of(payload, (rex_size)length),
            &ack,
            &link->arena,
            0U,
            err
        );
        if (result == REX_OK && !ack.accepted) {
            rex_error_set(err, REX_ERR_INVALID, "reverse registration was rejected");
            result = REX_ERR_INVALID;
        }
        rex_arena_reset(&link->arena);
    }
    free(payload);
    return result;
}

void reverse_link_disconnect(daemon_state *daemon, link_state *link)
{
    if (daemon->links.active == link) {
        detach_sessions(daemon, rex_time_now());
        daemon->links.active = NULL;
    }
    if (daemon->links.candidate == link)
        daemon->links.candidate = NULL;
    reverse_link_teardown(link);
}

void reverse_link_set_active(daemon_state *daemon, link_state *link)
{
    daemon->links.active = link;
}

void reverse_link_reset_stream(link_state *link, exec_stream *stream, const char *component)
{
    if (stream == NULL)
        return;
    if (stream->id != 0U && link->mux != NULL) {
        rex_result reset = rex_yamux_reset_stream(link->mux, stream->id, NULL);

        if (reset != REX_OK && reset != REX_ERR_CLOSED) {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_WARN, component, "stream reset failed");
            rex_log_uint(&line, "stream", stream->id);
            rex_log_result(&line, reset);
            rex_log_flush(&line);
        }
    }
    clear_stream(stream);
}

void reverse_link_expire_candidate(daemon_state *daemon, rex_time now)
{
    link_state *candidate = daemon->links.candidate;
    rex_log_line line;

    if (candidate == NULL || rex_time_is_unset(candidate->handshake_deadline)
        || !rex_time_reached(now, candidate->handshake_deadline))
        return;
    rex_log_begin(&line, REX_LOG_WARN, "direct", "candidate timed out");
    rex_log_str(&line, "connection", candidate->connection);
    rex_log_flush(&line);
    reverse_link_disconnect(daemon, candidate);
}

static int link_is_candidate(daemon_state *daemon, link_state *link)
{
    return daemon->core->config.connection_mode == REX_CONNECTION_DIRECT
           && daemon->links.candidate == link;
}

rex_result reverse_link_flush_control_reply(daemon_state *daemon, link_state *link, rex_error *err)
{
    link_state *previous = NULL;
    rex_result result;
    rex_message_kind kind = link->control_reply_kind;
    int direct = daemon->core->config.connection_mode == REX_CONNECTION_DIRECT;

    if (kind == 0)
        return REX_OK;
    /* A candidate may have waited while the old active connection changed. */
    if (kind == REX_MSG_ACTIVATED && direct) {
        if (daemon->links.candidate != link
            || strcmp(link->observed_connection, active_connection_id(daemon)) != 0) {
            rex_error_set(err, REX_ERR_INVALID, "candidate activation became stale");
            return REX_ERR_INVALID;
        }
        previous = daemon->links.active;
    }
    result = rex_yamux_write_stream_owned(link->mux, link->control_id, &link->control_reply, err);
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result != REX_OK)
        return result;
    rex_buf_free(&link->control_reply);
    link->control_reply_kind = 0;
    if (kind == REX_MSG_WELCOME) {
        link->state = REVERSE_WAIT_ACTIVATE;
    } else {
        /* Commit the handover exactly once, after accepting Activated. */
        if (previous != NULL && previous != link) {
            reverse_link_disconnect(daemon, previous);
        }
        if (direct) {
            daemon->links.active = link;
            daemon->links.candidate = NULL;
        }
        link->state = REVERSE_DONE;
        reattach_owned_sessions(daemon, link);
        link->next_ping = rex_time_add(
            rex_time_now(),
            rex_duration_ms(daemon->core->config.liveness_interval_ms)
        );
        link->ping_deadline = rex_time_from_ms(0U);
        link->ping_value = 0U;
        link->missed_pongs = 0U;
        link->ping_pending = REX_FALSE;
        link->ping_queued = REX_FALSE;
        {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_INFO, "reverse", "ready");
            rex_log_str(&line, "connection", link->connection);
            rex_log_flush(&line);
        }
    }
    return REX_OK;
}

static rex_result queue_control_reply(
    daemon_state *daemon,
    link_state *link,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
)
{
    rex_result result = rex_envelope_wrap(body, kind, err);

    if (result != REX_OK)
        return result;
    rex_buf_free(&link->control_reply);
    link->control_reply = *body;
    rex_buf_init(body);
    link->control_reply_kind = kind;
    return reverse_link_flush_control_reply(daemon, link, err);
}

static rex_result
handle_hello(daemon_state *daemon, link_state *link, rex_view body, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_wire_Hello hello;
    rex_buf welcome;
    rex_result result;
    rex_u16 major;
    rex_u16 min_minor;
    rex_u16 max_minor;

    if (body.len < 10U || memcmp(body.data, REX_PROTOCOL_MAGIC, 8U) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "invalid hello preface");
        return REX_ERR_INVALID;
    }
    major = (rex_u16)body.data[8] | (rex_u16)((rex_u16)body.data[9] << 8U);
    if (major != REX_PROTOCOL_MAJOR) {
        rex_error_set(err, REX_ERR_INVALID, "unsupported protocol major");
        return REX_ERR_INVALID;
    }
    rex_arena_reset(&link->arena);
    memset(&hello, 0, sizeof(hello));
    result = rex_wire_Hello_decode(
        view_of(body.data + 10U, body.len - 10U),
        &hello,
        &link->arena,
        0U,
        err
    );
    if (result != REX_OK)
        return result;
    min_minor = REX_MAX(hello.min_minor, REX_PROTOCOL_MIN_MINOR);
    max_minor = REX_MIN(hello.max_minor, REX_PROTOCOL_MAX_MINOR);
    if (min_minor > max_minor) {
        rex_error_set(err, REX_ERR_INVALID, "no compatible protocol minor");
        return REX_ERR_INVALID;
    }
    if (hello.broker_id.len == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "broker identity is empty");
        return REX_ERR_INVALID;
    }
    if (!broker_allowed(&core->config, hello.broker_id)) {
        rex_error_set(err, REX_ERR_INVALID, "broker identity is not allowed");
        return REX_ERR_INVALID;
    }
    if (hello.broker_id.len >= sizeof(link->broker_id)) {
        rex_error_set(err, REX_ERR_INVALID, "broker identity is too long");
        return REX_ERR_INVALID;
    }
    link->protocol_minor = max_minor;
    memcpy(link->broker_id, hello.broker_id.data, hello.broker_id.len);
    link->broker_id[hello.broker_id.len] = '\0';
    if (core->config.connection_mode == REX_CONNECTION_DIRECT) {
        rex_strlcpy(
            link->observed_connection,
            active_connection_id(daemon),
            sizeof(link->observed_connection)
        );
    }
    result = build_welcome(daemon, link, &welcome, err);
    if (result == REX_OK) {
        result = queue_control_reply(daemon, link, REX_MSG_WELCOME, &welcome, err);
        rex_buf_free(&welcome);
    }
    rex_arena_reset(&link->arena);
    return result;
}

static rex_result
handle_activate(daemon_state *daemon, link_state *link, rex_view body, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_wire_Activate activate;
    rex_wire_Activated activated;
    rex_buf reply;
    rex_result result;
    int direct = core->config.connection_mode == REX_CONNECTION_DIRECT;

    rex_arena_reset(&link->arena);
    memset(&activate, 0, sizeof(activate));
    result = rex_wire_Activate_decode(body, &activate, &link->arena, link->protocol_minor, err);
    if (result != REX_OK)
        return result;
    if (!str_equal(activate.connection_id, link->connection)) {
        rex_error_set(err, REX_ERR_INVALID, "activation connection id mismatch");
        return REX_ERR_INVALID;
    }
    if (direct && daemon->links.candidate != link) {
        rex_error_set(err, REX_ERR_INVALID, "activation is not for a candidate link");
        return REX_ERR_INVALID;
    }
    if (direct && strcmp(link->observed_connection, active_connection_id(daemon)) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "candidate observed a stale active connection");
        return REX_ERR_INVALID;
    }
    memset(&activated, 0, sizeof(activated));
    activated.connection_id = str_of(link->connection);
    rex_buf_init(&reply);
    result = rex_wire_Activated_write(&reply, &activated, link->protocol_minor, err);
    if (result == REX_OK)
        result = queue_control_reply(daemon, link, REX_MSG_ACTIVATED, &reply, err);
    rex_buf_free(&reply);
    rex_arena_reset(&link->arena);
    return result;
}

rex_result reverse_link_process_control(daemon_state *daemon, link_state *link, rex_error *err)
{
    rex_core *core = daemon->core;
    for (;;) {
        rex_message_kind kind;
        rex_view body;
        rex_size consumed;
        rex_envelope_status status;
        rex_result result;

        if (link->control_reply_kind != 0)
            return REX_OK;
        status = rex_envelope_decode_limited(
            view_of(link->control_input.data, link->control_input.len),
            core->config.max_envelope_bytes,
            &kind,
            &body,
            &consumed,
            err
        );
        if (status == REX_ENVELOPE_TRUNCATED)
            return REX_OK;
        if (status != REX_ENVELOPE_OK)
            return REX_ERR_INVALID;
        if (kind == REX_MSG_HELLO && link->state == REVERSE_WAIT_HELLO) {
            result = handle_hello(daemon, link, body, err);
        } else if (kind == REX_MSG_ACTIVATE && link->state == REVERSE_WAIT_ACTIVATE) {
            result = handle_activate(daemon, link, body, err);
        } else if (kind == REX_MSG_ERROR) {
            rex_error_set(err, REX_ERR_INVALID, "peer rejected the handshake");
            result = REX_ERR_INVALID;
        } else {
            rex_error_set(err, REX_ERR_INVALID, "unexpected control message");
            result = REX_ERR_INVALID;
        }
        if (result != REX_OK)
            return result;
        rex_buf_consume(&link->control_input, consumed);
    }
}

static rex_result
process_stream_input(daemon_state *daemon, link_state *link, exec_stream *stream, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_result result = REX_OK;

    for (;;) {
        if (stream->id == 0U || stream->role == REVERSE_STREAM_REPLY)
            return REX_OK;
        if (stream->role == REVERSE_STREAM_FILE)
            return reverse_file_input(daemon, link, stream, err);
        if (stream->role == REVERSE_STREAM_TRANSFER) {
            return reverse_transfer_process_input(daemon, link, stream->id, err);
        }
        if (stream->role == REVERSE_STREAM_INPUT) {
            rex_message_kind kind;
            rex_view body;
            rex_size consumed;
            rex_envelope_status status;

            status = rex_envelope_decode_limited(
                view_of(stream->input.data, stream->input.len),
                core->config.max_envelope_bytes,
                &kind,
                &body,
                &consumed,
                err
            );
            if (status == REX_ENVELOPE_TRUNCATED)
                return REX_OK;
            if (status != REX_ENVELOPE_OK || kind != REX_MSG_RAW_DATA) {
                return finish_stream_error(
                    daemon,
                    link,
                    stream,
                    "invalid_input",
                    "bad_request",
                    "unexpected exec input frame",
                    err
                );
            }
            if (!stream->input_rejected) {
                if (stream->interrupt_len + body.len > sizeof(stream->interrupt_data)) {
                    stream->input_rejected = 1;
                } else {
                    memcpy(stream->interrupt_data + stream->interrupt_len, body.data, body.len);
                    stream->interrupt_len += body.len;
                }
            }
            stream->received += (rex_u64)body.len;
            rex_buf_consume(&stream->input, consumed);
            continue;
        }
        if (stream->role == REVERSE_STREAM_REQUEST || stream->role == REVERSE_STREAM_RELEASE_WAIT)
            return REX_OK;

        {
            rex_message_kind kind;
            rex_view body;
            rex_size consumed;
            rex_envelope_status status;

            status = rex_envelope_decode_limited(
                view_of(stream->input.data, stream->input.len),
                core->config.max_envelope_bytes,
                &kind,
                &body,
                &consumed,
                err
            );
            if (status == REX_ENVELOPE_TRUNCATED)
                return REX_OK;
            if (status != REX_ENVELOPE_OK) {
                return finish_stream_error(
                    daemon,
                    link,
                    stream,
                    "invalid_input",
                    "bad_request",
                    "invalid exec stream envelope",
                    err
                );
            }
            if (stream->role == REVERSE_STREAM_UNKNOWN) {
                if (kind == REX_MSG_EXEC_OPEN) {
                    result = reverse_exec_handle_open(daemon, link, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_STOP) {
                    result = reverse_exec_handle_stop(daemon, link, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_RELEASE) {
                    result = reverse_exec_handle_release(daemon, link, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_WRITE_START) {
                    result = reverse_exec_handle_write_start(daemon, link, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXEC_INTERRUPT_REQUEST) {
                    result = reverse_exec_handle_interrupt(daemon, link, stream, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_FILE_READ_REQUEST || kind == REX_MSG_FILE_WRITE_START
                           || kind == REX_MSG_FILE_EDIT_REQUEST) {
                    result = reverse_file_open(daemon, link, stream, kind, body, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_EXPORT_OPEN) {
                    result = reverse_transfer_open(daemon, link, stream->id, body, 0, err);
                    if (result != REX_OK)
                        return result;
                } else if (kind == REX_MSG_IMPORT_OPEN) {
                    result = reverse_transfer_open(daemon, link, stream->id, body, 1, err);
                    if (result != REX_OK)
                        return result;
                } else {
                    return finish_stream_error(
                        daemon,
                        link,
                        stream,
                        "invalid_input",
                        "bad_request",
                        "unexpected exec stream message",
                        err
                    );
                }
            } else if (stream->role == REVERSE_STREAM_EXEC) {
                if (kind == REX_MSG_EXEC_TAKEOVER) {
                    stream->deadline = rex_time_from_ms(0U);
                    reverse_exec_stream_takeover(stream);
                } else if (kind != REX_MSG_EXEC_PROGRESS) {
                    return finish_stream_error(
                        daemon,
                        link,
                        stream,
                        "invalid_input",
                        "bad_request",
                        "unexpected exec output message",
                        err
                    );
                }
            }
            if (stream->id == 0U || stream->role == REVERSE_STREAM_REPLY)
                return REX_OK;
            rex_buf_consume(&stream->input, consumed);
            if (stream->role == REVERSE_STREAM_FILE) {
                reverse_file_precredited(stream);
                return reverse_file_input(daemon, link, stream, err);
            }
            if (stream->role == REVERSE_STREAM_REQUEST
                || stream->role == REVERSE_STREAM_RELEASE_WAIT)
                return REX_OK;
        }
    }
}

static rex_result
service_link_liveness(daemon_state *daemon, link_state *link, rex_time now, rex_error *err)
{
    rex_core *core = daemon->core;

    if (link->state != REVERSE_DONE || link->mux == NULL)
        return REX_OK;
    if (link->ping_pending) {
        if (rex_time_reached(now, link->ping_deadline)) {
            link->ping_pending = REX_FALSE;
            link->ping_queued = REX_FALSE;
            ++link->missed_pongs;
            {
                rex_log_line line;
                rex_log_begin(&line, REX_LOG_DEBUG, "reverse", "liveness probe missed");
                rex_log_uint(&line, "missed", link->missed_pongs);
                rex_log_flush(&line);
            }
            if (link->missed_pongs >= core->config.liveness_missed_pongs) {
                rex_error_set(err, REX_ERR_TIMEOUT, "reverse liveness probe failed");
                return REX_ERR_TIMEOUT;
            }
        } else if (!link->ping_queued) {
            rex_result result = rex_yamux_ping(link->mux, link->ping_value, err);

            if (result == REX_ERR_AGAIN)
                return REX_OK;
            if (result != REX_OK)
                return result;
            link->ping_queued = REX_TRUE;
            return REX_OK;
        } else {
            return REX_OK;
        }
    }
    if (!rex_time_is_unset(link->next_ping) && rex_time_reached(now, link->next_ping)) {
        rex_result result;

        ++link->ping_value;
        if (link->ping_value == 0U)
            ++link->ping_value;
        link->ping_pending = REX_TRUE;
        link->ping_queued = REX_FALSE;
        link->ping_deadline = rex_time_add(now, rex_duration_ms(core->config.liveness_timeout_ms));
        link->next_ping =
            rex_time_add(link->next_ping, rex_duration_ms(core->config.liveness_interval_ms));
        if (!rex_time_before(now, link->next_ping))
            link->next_ping = rex_time_add(now, rex_duration_ms(core->config.liveness_interval_ms));
        result = rex_yamux_ping(link->mux, link->ping_value, err);
        if (result == REX_ERR_AGAIN)
            return REX_OK;
        if (result != REX_OK)
            return result;
        link->ping_queued = REX_TRUE;
    }
    return REX_OK;
}

rex_result
reverse_link_expire_timers(daemon_state *daemon, link_state *link, rex_time now, rex_error *err)
{
    unsigned index;

    if (link == NULL)
        return REX_OK;
    if (link->state != REVERSE_DONE && !rex_time_is_unset(link->handshake_deadline)
        && rex_time_reached(now, link->handshake_deadline)) {
        rex_error_set(err, REX_ERR_TIMEOUT, "reverse handshake timed out");
        return REX_ERR_TIMEOUT;
    }
    {
        rex_result result = service_link_liveness(daemon, link, now, err);
        if (result != REX_OK)
            return result;
    }
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index) {
        exec_stream *stream = &link->streams[index];
        rex_result result;

        if (stream->id == 0U || rex_time_is_unset(stream->deadline)
            || rex_time_before(now, stream->deadline))
            continue;
        if (stream->role == REVERSE_STREAM_FILE)
            continue;
        if (stream->role == REVERSE_STREAM_REPLY) {
            result = rex_yamux_reset_stream(link->mux, stream->id, err);
            clear_stream(stream);
        } else if (reverse_exec_stream_timeout(daemon, stream)) {
            result = finish_stream_error(
                daemon,
                link,
                stream,
                "timeout",
                "request_timeout",
                "exec takeover timed out",
                err
            );
        } else if (stream->role == REVERSE_STREAM_INPUT) {
            result = finish_stream_error(
                daemon,
                link,
                stream,
                "timeout",
                "request_timeout",
                "exec input timed out",
                err
            );
        } else {
            stream->deadline = rex_time_from_ms(0U);
            result = REX_OK;
        }
        if (result != REX_OK)
            return result;
    }
    {
        rex_result result = reverse_file_expire(daemon, link, now, err);
        if (result != REX_OK)
            return result;
    }
    return reverse_transfer_expire(link, now, err);
}

static rex_result
append_input(rex_core *core, rex_buf *input, const void *data, rex_size len, rex_error *err)
{
    rex_size limit = core->config.max_envelope_bytes;

    if (limit > REX_SIZE_MAX - REVERSE_INPUT_SLACK)
        limit = REX_SIZE_MAX;
    else
        limit += REVERSE_INPUT_SLACK;
    if (len > limit || input->len > limit - len) {
        rex_error_set(err, REX_ERR_INVALID, "input buffer limit exceeded");
        return REX_ERR_INVALID;
    }
    return rex_buf_append(input, data, len, err);
}

rex_result reverse_link_handle_event(
    daemon_state *daemon,
    link_state *link,
    rex_yamux_event *event,
    rex_error *err
)
{
    rex_core *core = daemon->core;
    exec_stream *stream;
    rex_result result = REX_OK;

    if (event->type == REX_YAMUX_EV_PING) {
        /* yamux has already queued the matching ACK. */
        return REX_OK;
    }
    if (event->type == REX_YAMUX_EV_PING_ACK) {
        if (link->ping_pending && event->ping_value == link->ping_value) {
            link->ping_pending = REX_FALSE;
            link->ping_queued = REX_FALSE;
            link->missed_pongs = 0U;
        }
        return REX_OK;
    }
    if (event->type == REX_YAMUX_EV_STREAM_OPENED) {
        if (link->control_id == 0U && link->state == REVERSE_WAIT_HELLO) {
            link->control_id = event->stream_id;
        } else if (link_is_candidate(daemon, link)) {
            result = rex_yamux_reset_stream(link->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
        } else if (open_stream(link, event->stream_id) == NULL) {
            result = rex_yamux_reset_stream(link->mux, event->stream_id, err);
        }
        return result;
    }
    if (event->type == REX_YAMUX_EV_STREAM_DATA) {
        if (event->stream_id != link->control_id && link_is_candidate(daemon, link)) {
            result = rex_yamux_reset_stream(link->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
            return result;
        }
        if (event->stream_id == link->control_id) {
            result = append_input(core, &link->control_input, event->data, event->len, err);
            if (result == REX_OK && event->len != 0U)
                result = rex_yamux_consume_stream(link->mux, event->stream_id, event->len, err);
            if (result == REX_OK)
                result = reverse_link_process_control(daemon, link, err);
            return result;
        }
        stream = find_stream(link, event->stream_id);
        if (stream == NULL) {
            result = rex_yamux_reset_stream(link->mux, event->stream_id, err);
            if (result == REX_ERR_INVALID)
                result = REX_OK;
            return result;
        }
        if (stream->role == REVERSE_STREAM_FILE)
            return reverse_file_data(daemon, link, stream, event->data, event->len, err);
        if (stream->role == REVERSE_STREAM_REPLY || stream->role == REVERSE_STREAM_RELEASE_WAIT)
            return rex_yamux_consume_stream(link->mux, stream->id, event->len, err);
        result = append_input(core, &stream->input, event->data, event->len, err);
        if (result == REX_OK && event->len != 0U)
            result = rex_yamux_consume_stream(link->mux, event->stream_id, event->len, err);
        if (result == REX_OK)
            result = process_stream_input(daemon, link, stream, err);
        return result;
    }
    if (event->type == REX_YAMUX_EV_STREAM_CLOSED || event->type == REX_YAMUX_EV_STREAM_RESET) {
        if (event->stream_id == link->control_id) {
            if (link->state != REVERSE_DONE) {
                rex_error_set(err, REX_ERR_INVALID, "control stream closed before activation");
                return REX_ERR_INVALID;
            }
            link->control_id = 0U;
            return REX_OK;
        }
        stream = find_stream(link, event->stream_id);
        if (stream != NULL) {
            if (stream->role == REVERSE_STREAM_FILE) {
                if (event->type == REX_YAMUX_EV_STREAM_RESET) {
                    clear_stream(stream);
                    return REX_OK;
                }
                return reverse_file_fin(daemon, link, stream, err);
            }
            if (event->type == REX_YAMUX_EV_STREAM_RESET) {
                if (stream->role == REVERSE_STREAM_TRANSFER) {
                    return reverse_transfer_abort_stream(link, stream->id, err);
                }
                reverse_exec_stream_reset(daemon, stream);
                clear_stream(stream);
                return REX_OK;
            }
            if (stream->role == REVERSE_STREAM_TRANSFER)
                return reverse_transfer_abort_stream(link, stream->id, err);
            result = reverse_exec_process_stream_closed(daemon, link, stream, err);
        }
        return result;
    }
    if (event->type == REX_YAMUX_EV_CONNECTION_CLOSED) {
        rex_error_set(err, REX_ERR_CLOSED, "yamux connection closed");
        return REX_ERR_CLOSED;
    }
    if (event->type == REX_YAMUX_EV_ERROR) {
        rex_error_set(err, REX_ERR_INVALID, rex_yamux_last_error(link->mux));
        return REX_ERR_INVALID;
    }
    return REX_OK;
}

rex_result reverse_link_process_yamux_events(
    daemon_state *daemon,
    link_state *link,
    unsigned *processed,
    rex_error *err
)
{
    rex_yamux_event event;
    unsigned count = 0U;

    while (count < REVERSE_EVENT_BUDGET && rex_yamux_next_event(link->mux, &event)) {
        rex_result result = reverse_link_handle_event(daemon, link, &event, err);
        rex_yamux_event_release(&event);
        if (result != REX_OK) {
            *processed = count;
            return result;
        }
        ++count;
    }
    *processed = count;
    return REX_OK;
}

void reverse_link_init(link_state *link)
{
    unsigned index;

    memset(link, 0, sizeof(*link));
    rex_buf_init(&link->control_input);
    rex_buf_init(&link->control_reply);
    reverse_transport_init(link);
    rex_arena_init(&link->arena);
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index)
        rex_buf_init(&link->streams[index].input);
}

static void link_close(link_state *link)
{
    if (link->mux != NULL) {
        rex_yamux_destroy(link->mux);
        link->mux = NULL;
    }
    reverse_transport_close(link);
}

static void link_invalidate(link_state *link)
{
    unsigned index;

    reverse_transfer_abort_slots(link);
    for (index = 0U; index < REVERSE_MAX_STREAMS; ++index)
        clear_stream(&link->streams[index]);
    rex_arena_reset(&link->arena);
    rex_buf_free(&link->control_input);
    rex_buf_init(&link->control_input);
    rex_buf_free(&link->control_reply);
    rex_buf_init(&link->control_reply);
    link->control_reply_kind = 0;
    link->state = REVERSE_WAIT_HELLO;
    link->control_id = 0U;
    link->protocol_minor = 0U;
    link->handshake_deadline = rex_time_from_ms(0U);
    link->next_ping = rex_time_from_ms(0U);
    link->ping_deadline = rex_time_from_ms(0U);
    link->ping_value = 0U;
    link->missed_pongs = 0U;
    link->ping_pending = REX_FALSE;
    link->ping_queued = REX_FALSE;
    link->connection[0] = '\0';
    link->broker_id[0] = '\0';
}

void reverse_link_teardown(link_state *link)
{
    link_close(link);
    link_invalidate(link);
}

rex_bool reverse_link_setup_candidate(
    daemon_state *daemon,
    link_state *slot,
    rex_net *net,
    rex_time now,
    rex_error *err
)
{
    reverse_link_init(slot);
    reverse_link_make_connection(daemon, slot);
    reverse_transport_set_net(slot, net);
    slot->handshake_deadline = rex_time_add(now, rex_duration_ms(REVERSE_HANDSHAKE_TIMEOUT_MS));
    slot->mux = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, err);
    if (slot->mux == NULL) {
        rex_log_line line;

        rex_log_begin(&line, REX_LOG_WARN, "direct", "candidate setup failed");
        rex_log_str(&line, "message", (err != NULL) ? err->message : "");
        rex_log_flush(&line);
        reverse_link_teardown(slot);
        return REX_FALSE;
    }
    daemon->links.candidate = slot;
    {
        rex_log_line line;

        rex_log_begin(&line, REX_LOG_INFO, "direct", "candidate accepted");
        rex_log_str(&line, "connection", slot->connection);
        rex_log_flush(&line);
    }
    return REX_TRUE;
}

rex_result reverse_link_connect(daemon_state *daemon, link_state *link, rex_error *err)
{
    rex_core *core = daemon->core;
    rex_time handshake_deadline;
    rex_result result;

    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "connecting");
        rex_log_str(&line, "broker", core->config.reverse_broker_host);
        rex_log_uint(&line, "port", core->config.reverse_broker_port);
        rex_log_str(&line, "target", core->config.target);
        rex_log_flush(&line);
    }
    result = reverse_transport_connect(
        link,
        core->config.reverse_broker_host,
        core->config.reverse_broker_port,
        REVERSE_CONNECT_TIMEOUT_MS,
        err
    );
    if (result != REX_OK)
        return result;
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "connected");
        rex_log_flush(&line);
    }
    handshake_deadline =
        rex_time_add(rex_time_now(), rex_duration_ms(REVERSE_HANDSHAKE_TIMEOUT_MS));
    link->handshake_deadline = handshake_deadline;
    result = reverse_link_send_registration(daemon, link, handshake_deadline, err);
    if (result != REX_OK)
        return result;
    result = reverse_link_recv_registration_ack(daemon, link, handshake_deadline, err);
    if (result != REX_OK)
        return result;
    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "reverse", "registered");
        rex_log_str(&line, "target", core->config.target);
        rex_log_str(&line, "instance", daemon->instance_text);
        rex_log_flush(&line);
    }
    link->mux = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, err);
    if (link->mux == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "yamux allocation failed");
        return REX_ERR_NOMEM;
    }
    return REX_OK;
}

rex_u32 reverse_link_wait_timeout_ms(daemon_state *daemon, link_state *link)
{
    if (reverse_transport_pending(link) != 0U)
        return REVERSE_WAIT_BUSY;
    if (link->state != REVERSE_DONE)
        return REVERSE_WAIT_ACTIVE;
    if (reverse_exec_has_sessions(daemon))
        return REVERSE_WAIT_ACTIVE;
    if (reverse_transfer_active(link) || reverse_file_active(link))
        return REVERSE_WAIT_ACTIVE;
    return REVERSE_WAIT_IDLE;
}

int reverse_link_needs_socket_input(daemon_state *daemon, link_state *link)
{
    if (link == NULL || link->mux == NULL || rex_yamux_input_blocked(link->mux))
        return 0;
    if (link->state != REVERSE_DONE || reverse_transfer_active(link) || reverse_file_active(link)
        || reverse_transport_pending(link) != 0U)
        return 1;
    if (reverse_link_has_pending_replies(link))
        return 1;
    if (daemon->links.active != link)
        return 0;
    return reverse_exec_has_output(daemon);
}
