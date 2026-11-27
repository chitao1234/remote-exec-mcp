#include "rex/rex_reverse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_envelope.h"
#include "rex/rex_net.h"
#include "rex/rex_yamux.h"
#include "rex/generated/contract.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"

enum {
    REVERSE_WAIT_HELLO = 0,
    REVERSE_WAIT_ACTIVATE,
    REVERSE_DONE
};

typedef struct {
    rex_net *net;
    rex_yamux *mux;
    rex_u32 control_id;
    int state;
    rex_buf control_input;
    rex_arena arena;
    char instance[17];
    char connection[17];
    rex_wire_InstanceId instance_id;
} reverse_state;

static rex_view view_of(const void *data, rex_size len)
{
    rex_view view;
    view.data = (const rex_u8 *)data;
    view.len = len;
    return view;
}

static rex_str str_of(const char *value)
{
    rex_str text;
    text.data = (char *)value;
    text.len = strlen(value);
    return text;
}

static rex_bool str_equal(rex_str value, const char *expected)
{
    rex_size length = strlen(expected);
    return value.len == length
        && (length == 0U || memcmp(value.data, expected, length) == 0);
}

static const char *host_arch(void)
{
#if defined(__WATCOMC__)
    return "i386";
#else
    return (sizeof(void *) == 8U) ? "x86_64" : "i386";
#endif
}

static void make_identity(rex_core *core, reverse_state *state)
{
    static unsigned long counter;
    unsigned long seed;
    unsigned index;

    ++counter;
    seed = (unsigned long)rex_port_now_ms(core->port) + counter;
    snprintf(state->instance, sizeof(state->instance), "c89-inst-%07lu", seed % 10000000UL);
    snprintf(
        state->connection,
        sizeof(state->connection),
        "c89-conn-%07lu",
        (seed ^ 0x5A5AUL) % 10000000UL
    );
    for (index = 0U; index < 16U; ++index)
        state->instance_id.value[index] = (rex_u8)state->instance[index];
}

static rex_result build_welcome(
    rex_core *core,
    reverse_state *state,
    rex_buf *body,
    rex_error *err
)
{
    rex_wire_Welcome welcome;
    rex_buf tlv;
    rex_result result;
    rex_u8 major[2];

    memset(&welcome, 0, sizeof(welcome));
    welcome.protocol_minor = 0U;
    welcome.daemon_id = str_of(core->config.daemon_id);
    welcome.instance_id = state->instance_id;
    welcome.connection_id = str_of(state->connection);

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
    welcome.metadata.daemon_instance_id.data = state->instance;
    welcome.metadata.daemon_instance_id.len = 16U;
    welcome.metadata.identity.daemon_version = str_of("c89-mini");
    welcome.metadata.identity.hostname = str_of(rex_port_name(core->port));
    welcome.metadata.identity.platform = str_of(rex_port_name(core->port));
    welcome.metadata.identity.arch = str_of(host_arch());
    welcome.metadata.capabilities.supports_exec = REX_TRUE;
    welcome.metadata.capabilities.supports_apply_patch = REX_FALSE;
    welcome.metadata.capabilities.supports_pty = REX_FALSE;
    welcome.metadata.capabilities.supports_port_forward = REX_FALSE;
    welcome.metadata.capabilities.supports_file_tools = REX_FALSE;
    welcome.metadata.supports_image_read = REX_FALSE;
    welcome.metadata.supports_transcript_sink = REX_FALSE;
    welcome.metadata.supports_transfer_compression = REX_FALSE;

    rex_buf_init(&tlv);
    result = rex_wire_Welcome_write(&tlv, &welcome, 0U, err);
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

static rex_result recv_exact(rex_net *net, void *data, rex_size len, rex_error *err)
{
    rex_u8 *bytes = (rex_u8 *)data;
    rex_size offset = 0U;

    while (offset < len) {
        rex_size got = 0U;
        rex_result result = rex_net_recv(
            net,
            bytes + offset,
            len - offset,
            &got,
            5000U,
            err
        );
        if (result == REX_ERR_TIMEOUT) {
            rex_error_set(err, REX_ERR_TIMEOUT, "reverse registration timed out");
            return REX_ERR_TIMEOUT;
        }
        if (result != REX_OK)
            return result;
        if (got == 0U) {
            rex_error_set(err, REX_ERR_CLOSED, "reverse connection closed during registration");
            return REX_ERR_CLOSED;
        }
        offset += got;
    }
    return REX_OK;
}

static rex_result send_registration(rex_core *core, reverse_state *state, rex_error *err)
{
    rex_wire_ReverseRegistration registration;
    rex_buf tlv;
    rex_buf out;
    rex_u8 length[4];
    rex_u8 major[2];
    rex_result result;

    memset(&registration, 0, sizeof(registration));
    registration.target = str_of(core->config.target);
    registration.daemon_instance_id.data = state->instance;
    registration.daemon_instance_id.len = 16U;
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
        result = rex_net_send_all(state->net, out.data, out.len, err);
    rex_buf_free(&out);
    return result;
}

static rex_result recv_registration_ack(reverse_state *state, rex_error *err)
{
    rex_u8 preface[10];
    rex_u8 length_bytes[4];
    rex_u8 *payload;
    rex_u32 length;
    rex_u16 major;
    rex_wire_ReverseRegistrationAck ack;
    rex_result result;

    result = recv_exact(state->net, preface, sizeof(preface), err);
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
    result = recv_exact(state->net, length_bytes, sizeof(length_bytes), err);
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
    result = recv_exact(state->net, payload, (rex_size)length, err);
    if (result == REX_OK) {
        rex_arena_reset(&state->arena);
        memset(&ack, 0, sizeof(ack));
        result = rex_wire_ReverseRegistrationAck_decode(
            view_of(payload, (rex_size)length),
            &ack,
            &state->arena,
            0U,
            err
        );
        if (result == REX_OK && !ack.accepted) {
            rex_error_set(err, REX_ERR_INVALID, "reverse registration was rejected");
            result = REX_ERR_INVALID;
        }
        rex_arena_reset(&state->arena);
    }
    free(payload);
    return result;
}

static rex_result send_envelope(
    reverse_state *state,
    rex_message_kind kind,
    rex_buf *body,
    rex_error *err
)
{
    rex_buf envelope;
    rex_size accepted = 0U;
    rex_result result;

    rex_buf_init(&envelope);
    result = rex_envelope_encode(&envelope, kind, view_of(body->data, body->len), err);
    if (result == REX_OK) {
        result = rex_yamux_write_stream(
            state->mux,
            state->control_id,
            envelope.data,
            envelope.len,
            &accepted,
            err
        );
    }
    rex_buf_free(&envelope);
    return result;
}

static rex_result handle_hello(
    rex_core *core,
    reverse_state *state,
    rex_view body,
    rex_error *err
)
{
    rex_wire_Hello hello;
    rex_buf welcome;
    rex_result result;
    rex_u16 major;

    if (body.len < 10U || memcmp(body.data, REX_PROTOCOL_MAGIC, 8U) != 0) {
        rex_error_set(err, REX_ERR_INVALID, "invalid hello preface");
        return REX_ERR_INVALID;
    }
    major = (rex_u16)body.data[8] | (rex_u16)((rex_u16)body.data[9] << 8U);
    if (major != REX_PROTOCOL_MAJOR) {
        rex_error_set(err, REX_ERR_INVALID, "unsupported protocol major");
        return REX_ERR_INVALID;
    }
    rex_arena_reset(&state->arena);
    memset(&hello, 0, sizeof(hello));
    result = rex_wire_Hello_decode(
        view_of(body.data + 10U, body.len - 10U),
        &hello,
        &state->arena,
        0U,
        err
    );
    if (result != REX_OK)
        return result;
    if (hello.min_minor > REX_PROTOCOL_MAX_MINOR) {
        rex_error_set(err, REX_ERR_INVALID, "no compatible protocol minor");
        return REX_ERR_INVALID;
    }
    result = build_welcome(core, state, &welcome, err);
    if (result == REX_OK) {
        result = send_envelope(state, REX_MSG_WELCOME, &welcome, err);
        rex_buf_free(&welcome);
    }
    rex_arena_reset(&state->arena);
    if (result == REX_OK)
        state->state = REVERSE_WAIT_ACTIVATE;
    return result;
}

static rex_result handle_activate(
    reverse_state *state,
    rex_view body,
    rex_error *err
)
{
    rex_wire_Activate activate;
    rex_wire_Activated activated;
    rex_buf reply;
    rex_result result;

    rex_arena_reset(&state->arena);
    memset(&activate, 0, sizeof(activate));
    result = rex_wire_Activate_decode(body, &activate, &state->arena, 0U, err);
    if (result != REX_OK)
        return result;
    if (!str_equal(activate.connection_id, state->connection)) {
        rex_error_set(err, REX_ERR_INVALID, "activation connection id mismatch");
        return REX_ERR_INVALID;
    }
    memset(&activated, 0, sizeof(activated));
    activated.connection_id = str_of(state->connection);
    rex_buf_init(&reply);
    result = rex_wire_Activated_write(&reply, &activated, 0U, err);
    if (result == REX_OK)
        result = send_envelope(state, REX_MSG_ACTIVATED, &reply, err);
    rex_buf_free(&reply);
    rex_arena_reset(&state->arena);
    if (result == REX_OK)
        state->state = REVERSE_DONE;
    return result;
}

static rex_result process_control(
    rex_core *core,
    reverse_state *state,
    rex_error *err
)
{
    for (;;) {
        rex_message_kind kind;
        rex_view body;
        rex_size consumed;
        rex_envelope_status status;
        rex_result result;

        status = rex_envelope_decode_limited(
            view_of(state->control_input.data, state->control_input.len),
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
        if (kind == REX_MSG_HELLO && state->state == REVERSE_WAIT_HELLO) {
            result = handle_hello(core, state, body, err);
        } else if (kind == REX_MSG_ACTIVATE && state->state == REVERSE_WAIT_ACTIVATE) {
            result = handle_activate(state, body, err);
        } else if (kind == REX_MSG_ERROR) {
            rex_error_set(err, REX_ERR_INVALID, "peer rejected the handshake");
            result = REX_ERR_INVALID;
        } else {
            rex_error_set(err, REX_ERR_INVALID, "unexpected control message");
            result = REX_ERR_INVALID;
        }
        if (result != REX_OK)
            return result;
        rex_buf_consume(&state->control_input, consumed);
    }
}

rex_result rex_reverse_run(rex_core *core, rex_error *err)
{
    reverse_state state;
    rex_result result;
    rex_bool running;

    if (core == NULL || core->port == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid reverse core");
        return REX_ERR_INVALID;
    }
    if (core->config.daemon_id[0] == '\0' || core->config.target[0] == '\0') {
        rex_error_set(err, REX_ERR_INVALID, "target and daemon_id are required");
        return REX_ERR_INVALID;
    }
    if (core->config.reverse_broker_host[0] == '\0'
        || core->config.reverse_broker_port == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "reverse broker address is required");
        return REX_ERR_INVALID;
    }
    memset(&state, 0, sizeof(state));
    make_identity(core, &state);
    rex_buf_init(&state.control_input);
    rex_arena_init(&state.arena);

    result = rex_net_connect(
        core->config.reverse_broker_host,
        core->config.reverse_broker_port,
        5000U,
        &state.net,
        err
    );
    if (result != REX_OK)
        goto done;
    result = send_registration(core, &state, err);
    if (result != REX_OK)
        goto done;
    result = recv_registration_ack(&state, err);
    if (result != REX_OK)
        goto done;
    state.mux = rex_yamux_create(REX_YAMUX_MODE_SERVER, NULL, err);
    if (state.mux == NULL) {
        result = REX_ERR_NOMEM;
        goto done;
    }

    running = REX_TRUE;
    while (running) {
        rex_yamux_frame frame;
        rex_u8 buffer[4096];
        rex_size got = 0U;
        rex_yamux_event event;

        while (rex_yamux_next_frame(state.mux, &frame)) {
            result = rex_net_send_all(state.net, frame.header, REX_YAMUX_HEADER_LEN, err);
            if (result == REX_OK)
                result = rex_net_send_all(state.net, frame.body, frame.body_len, err);
            rex_yamux_frame_release(&frame);
            if (result != REX_OK) {
                running = REX_FALSE;
                break;
            }
        }
        if (!running)
            break;

        result = rex_net_recv(state.net, buffer, sizeof(buffer), &got, 200U, err);
        if (result == REX_ERR_TIMEOUT)
            continue;
        if (result != REX_OK) {
            running = REX_FALSE;
            break;
        }
        if (got == 0U) {
            result = REX_OK;
            running = REX_FALSE;
            break;
        }
        result = rex_yamux_input(state.mux, buffer, got, err);
        if (result != REX_OK) {
            running = REX_FALSE;
            break;
        }
        while (rex_yamux_next_event(state.mux, &event)) {
            if (event.type == REX_YAMUX_EV_STREAM_OPENED) {
                if (state.control_id == 0U) {
                    state.control_id = event.stream_id;
                    state.state = REVERSE_WAIT_HELLO;
                } else {
                    (void)rex_yamux_reset_stream(state.mux, event.stream_id, NULL);
                }
            } else if (event.type == REX_YAMUX_EV_STREAM_DATA) {
                if (event.stream_id == state.control_id) {
                    result = rex_buf_append(
                        &state.control_input,
                        event.data,
                        event.len,
                        err
                    );
                    if (result == REX_OK)
                        result = process_control(core, &state, err);
                } else {
                    result = rex_yamux_reset_stream(state.mux, event.stream_id, NULL);
                }
            } else if (event.type == REX_YAMUX_EV_STREAM_CLOSED
                       || event.type == REX_YAMUX_EV_STREAM_RESET) {
                if (event.stream_id == state.control_id) {
                    if (state.state != REVERSE_DONE)
                        result = REX_ERR_INVALID;
                    state.control_id = 0U;
                }
            } else if (event.type == REX_YAMUX_EV_CONNECTION_CLOSED) {
                running = REX_FALSE;
            } else if (event.type == REX_YAMUX_EV_ERROR) {
                rex_error_set(err, REX_ERR_INVALID, rex_yamux_last_error(state.mux));
                result = REX_ERR_INVALID;
            }
            rex_yamux_event_release(&event);
            if (result != REX_OK) {
                running = REX_FALSE;
                break;
            }
        }
    }

done:
    if (state.mux != NULL)
        rex_yamux_destroy(state.mux);
    if (state.net != NULL)
        rex_net_close(state.net);
    rex_arena_reset(&state.arena);
    rex_buf_free(&state.control_input);
    return result;
}
