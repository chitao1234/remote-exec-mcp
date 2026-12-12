/*
 * Generic reverse-broker peer for the C89 daemon.
 *
 * The peer listens on loopback, starts the daemon through the same platform
 * runtime the daemon uses, accepts the reverse registration, and
 * then acts as the yamux client.  It exercises the exec flows that a broker
 * normally drives: output/exit, non-PTY stdin rejection and interrupt, stop,
 * release, and request timeouts.
 *
 * It contains no platform-specific socket or process code: build it with the
 * POSIX backend for host validation, or with the OS/2 backend for the
 * prebuilt OS/2 test bundle.
 */

#include <stdarg.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_platform.h"

#if defined(REX_PLATFORM_OS2)
#define INCL_DOS
#include <direct.h>
#include <process.h>
#define peer_mkdir(path) mkdir(path)
#define peer_rmdir(path) rmdir(path)
#else
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#define peer_mkdir(path) mkdir((path), 0755)
#define peer_rmdir(path) rmdir(path)
#define peer_chmod(path, mode) chmod((path), (mode))
#endif

#include "rex/rex_block.h"
#include "rex/rex_buf.h"
#include "rex/rex_crash.h"
#include "rex/rex_encoding.h"
#include "rex/rex_envelope.h"
#include "rex/rex_error.h"
#include "rex/rex_net.h"
#include "rex/rex_runtime.h"
#include "rex/rex_wire.h"
#include "rex/rex_yamux.h"
#include "rex/rex_fs.h"
#include "rex/generated/contract.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"

static rex_result feed_yamux(rex_yamux *connection, const rex_u8 *data, rex_size len)
{
    while (len != 0U) {
        rex_u8 *dst = NULL;
        rex_size capacity = 0U;
        rex_result result = rex_yamux_input_reserve(connection, &dst, &capacity, NULL);

        if (result != REX_OK)
            return result;
        if (capacity > len)
            capacity = len;
        memcpy(dst, data, capacity);
        result = rex_yamux_input_commit(connection, capacity, NULL);
        if (result != REX_OK)
            return result;
        data += capacity;
        len -= capacity;
    }
    return REX_OK;
}

#define PEER_TARGET "c89-peer"
#define PEER_DAEMON_ID "00000000-0000-4000-8000-0000000000c3"
#define PEER_BROKER_PRIMARY "00000000-0000-4000-8000-0000000000b1"
#define PEER_BROKER_FOREIGN "00000000-0000-4000-8000-0000000000b2"
#define PEER_DAEMON_NAME "remote-exec-daemon-c89"
#define PEER_CONFIG_NAME "c89-peer.ini"
#define CONFIG_WORKDIR_NAME "C89A"
#define REQUEST_WORKDIR_NAME "C89B"
#define PEER_CONFIG_SHELL_NAME "c89-peer-shell.sh"

#define PEER_REQUEST_TIMEOUT_MS 2000U
#define PEER_HANDSHAKE_TIMEOUT_MS 15000U
#define PEER_EXEC_TIMEOUT_MS 20000U
#define PEER_SPAWN_TIMEOUT_MS 15000U
#define PEER_TTL_SECONDS 5U
/* Keep completed stream history across all cases, including Transfer relays. */
#define PEER_MAX_STREAMS 256U
#define PEER_READ_BYTES 16384U
#define PEER_TX_BYTES (64U * 1024U)
#define PEER_MAX_ID 96U
#define PEER_PATH_BYTES 512U
#define PEER_DAEMON_LOG_BYTES 8192U
#define PEER_LARGE_BYTES 307200U
#define PEER_RESUME_BYTES 200000U
#define PEER_SESSION_LIMIT 8U
#define PEER_TRACKED_SESSION_CAPACITY (PEER_SESSION_LIMIT * 2U)

typedef struct {
    rex_u32 id;
    rex_buf input;
    int closed;
    int reset;
} peer_stream;

typedef struct {
    int os2;
    const char *shell;
    const char *long_command;
    char self_command[PEER_PATH_BYTES];
    char daemon_command[PEER_PATH_BYTES];
} peer_environment;

typedef struct peer {
    rex_loop *loop;
    rex_spawner *spawner;
    rex_block_pool blocks;
    rex_proc *daemon;
    rex_source *daemon_source;
    rex_u64 daemon_log_cursor;
    struct peer *daemon_owner;
    int daemon_capture_failed;
    int daemon_exited;
    int daemon_exit_code;
    int transport_failed;
    rex_net *listener;
    rex_net *net;
    rex_yamux *mux;
    rex_u16 protocol_minor;
    peer_stream streams[PEER_MAX_STREAMS];
    rex_buf daemon_log;
    rex_buf tx;
    char config_workdir[PEER_PATH_BYTES];
    char request_workdir[PEER_PATH_BYTES];
    char config_shell[PEER_PATH_BYTES];
    char utf8_probe[8];
    char daemon_instance[17];
    char connection_id[PEER_MAX_ID];
    int direct;
    char listen_host[PEER_MAX_ID];
    rex_u16 listen_port;
    peer_environment environment;
    const char *case_name;
    const char *case_skip_reason;
    int case_setup_failed;
    unsigned failures;
    int dumped_streams;
    unsigned checks;
    char tracked_sessions[PEER_TRACKED_SESSION_CAPACITY][PEER_MAX_ID];
    unsigned tracked_session_count;
} peer;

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

static int peer_read_text(const char *path, char *out, rex_size capacity);

static int utf8_valid(const rex_buf *buffer)
{
    rex_size index = 0U;

    while (index < buffer->len) {
        unsigned first = buffer->data[index];
        rex_size length;
        rex_size offset;

        if (first < 0x80U) {
            ++index;
            continue;
        }
        if (first >= 0xC2U && first <= 0xDFU)
            length = 2U;
        else if (first >= 0xE0U && first <= 0xEFU)
            length = 3U;
        else if (first >= 0xF0U && first <= 0xF4U)
            length = 4U;
        else
            return 0;
        if (index + length > buffer->len)
            return 0;
        for (offset = 1U; offset < length; ++offset) {
            if ((buffer->data[index + offset] & 0xC0U) != 0x80U)
                return 0;
        }
        index += length;
    }
    return 1;
}

/* Picks a UTF-8 probe the active OS/2 codepage can represent. */
static int select_utf8_probe(char *out, rex_size capacity)
{
#if defined(REX_PLATFORM_OS2)
    static const char *const candidates[] = {"\xc3\xa9", "\xe4\xb8\xad", "\xd0\xaf", "\xce\xa9"};
    unsigned index;

    for (index = 0U; index < REX_ARRAY_SIZE(candidates); ++index) {
        char *converted = NULL;
        rex_error error;
        rex_result result;

        rex_error_clear(&error);
        result = rex_encoding_input(candidates[index], &converted, &error);
        if (result == REX_OK) {
            free(converted);
            snprintf(out, capacity, "%s", candidates[index]);
            return 1;
        }
    }
    out[0] = '\0';
    return 0;
#else
    snprintf(out, capacity, "%s", "\xc3\xa9");
    return 1;
#endif
}

static void dump_bytes(const char *label, const void *data, rex_size len)
{
    const rex_u8 *bytes = (const rex_u8 *)data;
    rex_size index;

    fprintf(stderr, "  %s len=%lu\n", label, (unsigned long)len);
    if (bytes == NULL || len == 0U)
        return;
    fprintf(stderr, "    hex:");
    for (index = 0U; index < len && index < 32U; ++index)
        fprintf(stderr, " %02x", (unsigned)bytes[index]);
    if (len > 32U)
        fprintf(stderr, " ...");
    fprintf(stderr, "\n    txt:");
    for (index = 0U; index < len && index < 96U; ++index) {
        unsigned value = (unsigned)bytes[index];
        fputc((value >= 32U && value < 127U) ? (int)value : '.', stderr);
    }
    if (len > 96U)
        fprintf(stderr, "...");
    fputc('\n', stderr);
}

static void peer_dump(peer *self)
{
    unsigned index;
    rex_size shown;

    if (self == NULL)
        return;
    fprintf(stderr, "  case: %s\n", self->case_name != NULL ? self->case_name : "(setup)");
    fprintf(stderr, "  checks=%u failures=%u\n", self->checks, self->failures);
    fprintf(
        stderr,
        "  daemon exit: seen=%d code=%d\n",
        self->daemon_exited,
        self->daemon_exit_code
    );
    if (!self->dumped_streams) {
        self->dumped_streams = 1;
        for (index = 0U; index < PEER_MAX_STREAMS; ++index) {
            if (self->streams[index].id != 0U) {
                fprintf(
                    stderr,
                    "  stream id=%lu buffered=%lu closed=%d reset=%d\n",
                    (unsigned long)self->streams[index].id,
                    (unsigned long)self->streams[index].input.len,
                    self->streams[index].closed,
                    self->streams[index].reset
                );
            }
        }
    }
    if (self->daemon_log.len != 0U) {
        shown = self->daemon_log.len;
        if (shown > 4096U)
            shown = 4096U;
        fprintf(stderr, "  daemon log (last %lu bytes):\n", (unsigned long)shown);
        fwrite(self->daemon_log.data + self->daemon_log.len - shown, 1U, shown, stderr);
        if (shown != self->daemon_log.len || self->daemon_log.data[shown - 1U] != '\n')
            fputc('\n', stderr);
    }
}

static void note_at(const char *file, int line, const char *message)
{
    fprintf(stderr, "FAIL %s:%d: %s\n", file, line, message);
}

static void failf_at(peer *self, const char *file, int line, const char *format, ...)
{
    va_list args;

    fprintf(stderr, "FAIL %s:%d: ", file, line);
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    if (self != NULL) {
        ++self->failures;
        peer_dump(self);
    }
}

static void fail_at(peer *self, const char *file, int line, const char *message)
{
    failf_at(self, file, line, "%s", message);
}

static int
check_int_at(peer *self, const char *file, int line, const char *what, long expected, long actual)
{
    ++self->checks;
    if (expected == actual)
        return 1;
    failf_at(self, file, line, "%s: expected %ld, actual %ld", what, expected, actual);
    return 0;
}

static int check_text_at(
    peer *self,
    const char *file,
    int line,
    const char *what,
    const char *expected,
    const char *actual
)
{
    ++self->checks;
    if (strcmp(expected, actual) == 0)
        return 1;
    failf_at(self, file, line, "%s: expected \"%s\", actual \"%s\"", what, expected, actual);
    return 0;
}

static int check_contains_at(
    peer *self,
    const char *file,
    int line,
    const char *what,
    const rex_buf *buffer,
    const char *needle
)
{
    rex_size length = strlen(needle);
    rex_size index;

    ++self->checks;
    if (buffer->len >= length) {
        for (index = 0U; index + length <= buffer->len; ++index) {
            if (memcmp(buffer->data + index, needle, length) == 0)
                return 1;
        }
    }
    failf_at(
        self,
        file,
        line,
        "%s: buffer does not contain \"%s\" (length=%lu)",
        what,
        needle,
        (unsigned long)buffer->len
    );
    dump_bytes("buffer", buffer->data, buffer->len);
    return 0;
}

static int check_excludes_at(
    peer *self,
    const char *file,
    int line,
    const char *what,
    const rex_buf *buffer,
    const char *needle
)
{
    rex_size length = strlen(needle);
    rex_size index;

    ++self->checks;
    if (buffer->len < length)
        return 1;
    for (index = 0U; index + length <= buffer->len; ++index) {
        if (memcmp(buffer->data + index, needle, length) == 0) {
            failf_at(self, file, line, "%s: buffer unexpectedly contains \"%s\"", what, needle);
            dump_bytes("buffer", buffer->data, buffer->len);
            return 0;
        }
    }
    return 1;
}

static int check_exit_at(
    peer *self,
    const char *file,
    int line,
    const char *what,
    const rex_wire_SourceTerminal *terminal,
    long expected
)
{
    ++self->checks;
    if (terminal->outcome.kind != REX_WIRE_SOURCE_OUTCOME_KIND_EXITED) {
        failf_at(
            self,
            file,
            line,
            "%s: outcome kind %lu (expected EXITED=%u)",
            what,
            (unsigned long)terminal->outcome.kind,
            (unsigned)REX_WIRE_SOURCE_OUTCOME_KIND_EXITED
        );
        return 0;
    }
    if (terminal->outcome.value.as_exited.kind != REX_WIRE_PROCESS_EXIT_KIND_CODE) {
        failf_at(
            self,
            file,
            line,
            "%s: process exit kind %lu (expected CODE=%u)",
            what,
            (unsigned long)terminal->outcome.value.as_exited.kind,
            (unsigned)REX_WIRE_PROCESS_EXIT_KIND_CODE
        );
        return 0;
    }
    if (terminal->outcome.value.as_exited.value.as_code != expected) {
        failf_at(
            self,
            file,
            line,
            "%s: expected exit code %ld, actual %ld",
            what,
            expected,
            (long)terminal->outcome.value.as_exited.value.as_code
        );
        return 0;
    }
    return 1;
}

#define NOTE(message) note_at(__FILE__, __LINE__, (message))
#define FAIL(self, message) fail_at((self), __FILE__, __LINE__, (message))
#define CHECK_INT(self, what, expected, actual) \
    check_int_at((self), __FILE__, __LINE__, (what), (long)(expected), (long)(actual))
#define CHECK_TEXT(self, what, expected, actual) \
    check_text_at((self), __FILE__, __LINE__, (what), (expected), (actual))
#define CHECK_CONTAINS(self, what, buffer, needle) \
    check_contains_at((self), __FILE__, __LINE__, (what), (buffer), (needle))
#define CHECK_EXCLUDES(self, what, buffer, needle) \
    check_excludes_at((self), __FILE__, __LINE__, (what), (buffer), (needle))
#define CHECK_EXIT(self, what, terminal, expected) \
    check_exit_at((self), __FILE__, __LINE__, (what), (terminal), (long)(expected))

static int
build_path(const char *directory, const char *name, char separator, char *out, rex_size capacity);

static void case_setup_fail(peer *self, const char *message)
{
    self->case_setup_failed = 1;
    FAIL(self, message);
}

static void case_skip(peer *self, const char *reason)
{
    self->case_skip_reason = reason;
}

/* Fixture failures must reach the case result even when the caller returns
   before making any assertions. */
static int case_path(
    peer *self,
    const char *directory,
    const char *name,
    char separator,
    char *out,
    rex_size capacity
)
{
    if (build_path(directory, name, separator, out, capacity))
        return 1;
    case_setup_fail(self, "fixture path is too long");
    return 0;
}

static int case_mkdir(peer *self, const char *path)
{
    if (peer_mkdir(path) == 0)
        return 1;
    case_setup_fail(self, "cannot create fixture directory");
    return 0;
}

static rex_time now_time(peer *self)
{
    REX_UNUSED(self);
    return rex_time_now();
}

static rex_time after_ms(rex_time base, rex_u32 ms)
{
    return rex_time_add(base, rex_duration_ms(ms));
}

static rex_u32 wait_ms(rex_time now, rex_time deadline)
{
    return rex_duration_timeout_ms(rex_time_remaining(now, deadline));
}

static rex_u64 elapsed_ms(rex_time start, rex_time now)
{
    return rex_duration_value(rex_time_since(start, now));
}

static int peer_loop_poll(peer *self, rex_loop *loop, rex_event *event)
{
    rex_bool has_event = REX_FALSE;
    rex_result result = rex_loop_poll_event(loop, event, &has_event);

    if (result != REX_OK) {
        failf_at(self, __FILE__, __LINE__, "loop poll failed: %s", rex_result_name(result));
        return -1;
    }
    return has_event ? 1 : 0;
}

static int peer_loop_wait(peer *self, rex_loop *loop, rex_event *event, rex_u32 timeout_ms)
{
    rex_bool has_event = REX_FALSE;
    rex_result result = rex_loop_wait_event(loop, event, timeout_ms, &has_event);

    if (result != REX_OK) {
        failf_at(self, __FILE__, __LINE__, "loop wait failed: %s", rex_result_name(result));
        return -1;
    }
    return has_event ? 1 : 0;
}

static void append_log(peer *self, const rex_u8 *data, rex_size len)
{
    if (data == NULL || len == 0U)
        return;
    if (self->daemon_log.len + len > PEER_DAEMON_LOG_BYTES) {
        rex_size drop = self->daemon_log.len + len - PEER_DAEMON_LOG_BYTES;
        if (drop > self->daemon_log.len)
            drop = self->daemon_log.len;
        rex_buf_consume(&self->daemon_log, drop);
    }
    if (self->daemon_log.len + len > PEER_DAEMON_LOG_BYTES)
        len = PEER_DAEMON_LOG_BYTES - self->daemon_log.len;
    rex_buf_append(&self->daemon_log, data, len, NULL);
}

static void capture_daemon_log(peer *self)
{
    peer *owner = self->daemon_owner != NULL ? self->daemon_owner : self;
    rex_source_view view;
    rex_size copied;
    char scratch[4096];

    if (owner->daemon_source == NULL)
        return;
    do {
        copied = rex_source_read(
            owner->daemon_source,
            owner->daemon_log_cursor,
            scratch,
            sizeof(scratch),
            &view
        );
        if (copied != 0U) {
            append_log(owner, (const rex_u8 *)scratch, copied);
            owner->daemon_log_cursor += copied;
            (void)rex_source_submit(owner->daemon_source, owner->daemon_log_cursor);
        }
    } while (copied != 0U);
    if (view.process == REX_PROCESS_EXITED) {
        owner->daemon_exited = 1;
        owner->daemon_exit_code = view.exit_code;
    }
    if (!owner->daemon_capture_failed
        && (view.capture == REX_CAPTURE_FAILED || view.process == REX_PROCESS_WAIT_FAILED)) {
        owner->daemon_capture_failed = 1;
        FAIL(owner, "daemon log capture or wait failed");
    }
    if (self != owner) {
        self->daemon_exited = owner->daemon_exited;
        self->daemon_exit_code = owner->daemon_exit_code;
    }
}

static void drain_port(peer *self)
{
    rex_event event;

    if (self->loop == NULL)
        return;
    for (;;) {
        int polled = peer_loop_poll(self, self->loop, &event);

        if (polled <= 0)
            break;
        capture_daemon_log(self);
    }
    capture_daemon_log(self);
}

/* 1 = received, 0 = timeout or closed. */
static int net_recv_exact(peer *self, void *data, rex_size len, rex_u32 timeout_ms)
{
    rex_u8 *bytes = (rex_u8 *)data;
    rex_size offset = 0U;
    rex_time deadline = after_ms(now_time(self), timeout_ms);

    while (offset < len) {
        rex_size got = 0U;
        rex_time now = now_time(self);
        rex_u32 remaining;
        rex_result result;

        if (rex_time_reached(now, deadline))
            return 0;
        remaining = wait_ms(now, deadline);
        drain_port(self);
        result = rex_net_recv(self->net, bytes + offset, len - offset, &got, remaining, NULL);
        if (result == REX_ERR_TIMEOUT)
            return 0;
        if (result != REX_OK || got == 0U)
            return 0;
        offset += got;
    }
    return 1;
}

/* Synchronous test-peer sends use readiness waits without changing socket mode. */
static rex_result net_send_exact(peer *self, const void *data, rex_size len, rex_u32 timeout_ms)
{
    const rex_u8 *bytes = (const rex_u8 *)data;
    rex_size offset = 0U;
    rex_time deadline = after_ms(now_time(self), timeout_ms);

    while (offset < len) {
        rex_size sent = 0U;
        rex_result result;
        rex_time now = now_time(self);

        if (rex_time_reached(now, deadline))
            return REX_ERR_TIMEOUT;
        drain_port(self);
        result = rex_net_send_partial(self->net, bytes + offset, len - offset, &sent, NULL);
        if (result == REX_ERR_AGAIN) {
            result = rex_net_wait_writable(self->net, wait_ms(now, deadline), NULL);
            if (result != REX_OK)
                return result;
            continue;
        }
        if (result != REX_OK)
            return result;
        offset += sent;
    }
    return REX_OK;
}

static peer_stream *stream_slot(peer *self, rex_u32 id, int create)
{
    unsigned index;

    for (index = 0U; index < PEER_MAX_STREAMS; ++index) {
        if (self->streams[index].id == id)
            return &self->streams[index];
    }
    if (!create)
        return NULL;
    for (index = 0U; index < PEER_MAX_STREAMS; ++index) {
        if (self->streams[index].id == 0U) {
            rex_buf_init(&self->streams[index].input);
            self->streams[index].id = id;
            return &self->streams[index];
        }
    }
    return NULL;
}

static int peer_flush(peer *self)
{
    rex_yamux_frame frame;
    rex_result result;

    /* Send headers with their bodies and batch small controls. Reuse bounded
       storage so ordinary RPCs do not pay for fragmented socket writes. */
    rex_buf_clear(&self->tx);
    result = rex_buf_reserve(&self->tx, PEER_TX_BYTES, NULL);
    if (result != REX_OK)
        goto failed;
    while (rex_yamux_next_frame(self->mux, &frame)) {
        if (frame.body_len > PEER_TX_BYTES - REX_YAMUX_HEADER_LEN) {
            rex_yamux_frame_release(&frame);
            result = REX_ERR_INVALID;
            goto failed;
        }
        if (self->tx.len + REX_YAMUX_HEADER_LEN + frame.body_len > PEER_TX_BYTES) {
            result = net_send_exact(self, self->tx.data, self->tx.len, PEER_REQUEST_TIMEOUT_MS);
            rex_buf_clear(&self->tx);
        }
        if (result == REX_OK)
            result = rex_buf_append(&self->tx, frame.header, REX_YAMUX_HEADER_LEN, NULL);
        if (result == REX_OK)
            result = rex_buf_append(&self->tx, frame.body, frame.body_len, NULL);
        rex_yamux_frame_release(&frame);
        if (result != REX_OK)
            goto failed;
    }
    if (self->tx.len != 0U) {
        result = net_send_exact(self, self->tx.data, self->tx.len, PEER_REQUEST_TIMEOUT_MS);
        if (result != REX_OK)
            goto failed;
    }
    rex_buf_clear(&self->tx);
    return 1;

failed:
    failf_at(
        self,
        __FILE__,
        __LINE__,
        "cannot flush yamux output: result=%s",
        rex_result_name(result)
    );
    self->transport_failed = 1;
    return 0;
}

static int peer_events(peer *self)
{
    rex_yamux_event event;

    while (rex_yamux_next_event(self->mux, &event)) {
        peer_stream *stream;
        int ok = 1;

        switch (event.type) {
        case REX_YAMUX_EV_STREAM_OPENED:
            if (stream_slot(self, event.stream_id, 1) == NULL) {
                FAIL(self, "stream table is full");
                ok = 0;
            }
            break;
        case REX_YAMUX_EV_STREAM_DATA:
            stream = stream_slot(self, event.stream_id, 1);
            if (stream == NULL) {
                FAIL(self, "data for an unknown stream");
                ok = 0;
            } else if (rex_buf_append(&stream->input, event.data, event.len, NULL) != REX_OK) {
                FAIL(self, "cannot buffer stream data");
                ok = 0;
            } else if (event.len != 0U && rex_yamux_has_stream(self->mux, event.stream_id)
                       && rex_yamux_consume_stream(self->mux, event.stream_id, event.len, NULL)
                              != REX_OK) {
                FAIL(self, "cannot update the receive window");
                ok = 0;
            }
            break;
        case REX_YAMUX_EV_STREAM_CLOSED:
            stream = stream_slot(self, event.stream_id, 1);
            if (stream != NULL)
                stream->closed = 1;
            break;
        case REX_YAMUX_EV_STREAM_RESET:
            stream = stream_slot(self, event.stream_id, 1);
            if (stream != NULL) {
                stream->reset = 1;
                stream->closed = 1;
            }
            break;
        case REX_YAMUX_EV_ERROR:
            NOTE(rex_yamux_last_error(self->mux));
            ++self->failures;
            ok = 0;
            break;
        default:
            break;
        }
        rex_yamux_event_release(&event);
        if (!ok)
            return 0;
    }
    return 1;
}

/* 1 = input processed, 0 = timeout, -1 = connection closed or failed. */
static int peer_pump(peer *self, rex_u32 timeout_ms)
{
    /* Pumps are serialized by the single-threaded test driver. */
    static rex_u8 buffer[PEER_READ_BYTES];
    rex_size got = 0U;
    rex_result result;

    drain_port(self);
    if (!peer_flush(self))
        return -1;
    result = rex_net_recv(self->net, buffer, sizeof(buffer), &got, timeout_ms, NULL);
    if (result == REX_ERR_TIMEOUT)
        return 0;
    if (result != REX_OK || got == 0U)
        return -1;
    if (feed_yamux(self->mux, buffer, got) != REX_OK) {
        NOTE(rex_yamux_last_error(self->mux));
        ++self->failures;
        return -1;
    }
    if (!peer_events(self))
        return -1;
    if (!peer_flush(self))
        return -1;
    return 1;
}

static int buffer_has(const rex_buf *buffer, const char *needle)
{
    rex_size length = strlen(needle);
    rex_size index;

    if (buffer == NULL || length == 0U || buffer->len < length)
        return 0;
    for (index = 0U; index + length <= buffer->len; ++index) {
        if (memcmp(buffer->data + index, needle, length) == 0)
            return 1;
    }
    return 0;
}

/* Wait until a stream has buffered a marker instead of sleeping a fixed time. */
static int wait_output(peer *self, rex_u32 stream_id, const char *needle, rex_u32 timeout_ms)
{
    rex_time deadline = after_ms(now_time(self), timeout_ms);

    for (;;) {
        peer_stream *stream = stream_slot(self, stream_id, 0);

        if (stream != NULL && buffer_has(&stream->input, needle))
            return 1;
        if (rex_time_reached(now_time(self), deadline))
            return 0;
        if (peer_pump(self, 50U) < 0)
            return 0;
    }
}

static int peer_open_stream(peer *self, rex_u32 *stream_id)
{
    if (rex_yamux_open_stream(self->mux, stream_id, NULL) != REX_OK) {
        FAIL(self, "cannot open a yamux stream");
        return 0;
    }
    if (!peer_flush(self))
        return 0;
    return 1;
}

static int peer_send(peer *self, rex_u32 stream_id, rex_message_kind kind, rex_buf *body)
{
    rex_buf envelope;
    rex_size accepted = 0U;
    rex_result result;

    rex_buf_init(&envelope);
    result = rex_envelope_encode(&envelope, kind, view_of(body->data, body->len), NULL);
    if (result == REX_OK) {
        rex_time deadline = after_ms(now_time(self), PEER_EXEC_TIMEOUT_MS);

        for (;;) {
            result = rex_yamux_write_stream(
                self->mux,
                stream_id,
                envelope.data,
                envelope.len,
                &accepted,
                NULL
            );
            if (result != REX_ERR_AGAIN)
                break;
            if (peer_pump(self, 50U) < 0)
                break;
            if (rex_time_reached(now_time(self), deadline)) {
                result = REX_ERR_TIMEOUT;
                break;
            }
        }
    }
    rex_buf_free(&envelope);
    if (result != REX_OK || accepted == 0U) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "cannot send kind=%lu stream=%lu body=%lu accepted=%lu result=%s",
            (unsigned long)kind,
            (unsigned long)stream_id,
            (unsigned long)body->len,
            (unsigned long)accepted,
            rex_result_name(result)
        );
        return 0;
    }
    if (!peer_flush(self))
        return 0;
    return 1;
}

static int peer_finish(peer *self, rex_u32 stream_id)
{
    if (rex_yamux_finish_stream(self->mux, stream_id, NULL) != REX_OK) {
        FAIL(self, "cannot finish a yamux stream");
        return 0;
    }
    if (!peer_flush(self))
        return 0;
    return 1;
}

static int peer_reset(peer *self, rex_u32 stream_id)
{
    if (rex_yamux_reset_stream(self->mux, stream_id, NULL) != REX_OK) {
        FAIL(self, "cannot reset a yamux stream");
        return 0;
    }
    if (!peer_flush(self))
        return 0;
    return 1;
}

/*
 * Reads the next envelope on a stream.  The body is copied into body.
 * Returns 1 on success, 0 on timeout, closed stream, or protocol failure.
 */
static int
peer_read(peer *self, rex_u32 stream_id, rex_message_kind *kind, rex_buf *body, rex_u32 timeout_ms)
{
    rex_time deadline = after_ms(now_time(self), timeout_ms);

    for (;;) {
        peer_stream *stream = stream_slot(self, stream_id, 1);
        rex_time now;
        rex_u32 step;
        int result;

        if (stream == NULL) {
            FAIL(self, "stream table is full");
            return 0;
        }
        if (stream->input.len != 0U) {
            rex_view message;
            rex_size consumed = 0U;
            rex_envelope_status status = rex_envelope_decode_limited(
                view_of(stream->input.data, stream->input.len),
                0U,
                kind,
                &message,
                &consumed,
                NULL
            );

            if (status == REX_ENVELOPE_OK) {
                rex_buf_clear(body);
                if (rex_buf_append(body, message.data, message.len, NULL) != REX_OK) {
                    FAIL(self, "cannot copy a message body");
                    return 0;
                }
                rex_buf_consume(&stream->input, consumed);
                return 1;
            }
            if (status == REX_ENVELOPE_INVALID) {
                failf_at(
                    self,
                    __FILE__,
                    __LINE__,
                    "invalid envelope on stream=%lu buffered=%lu",
                    (unsigned long)stream_id,
                    (unsigned long)stream->input.len
                );
                dump_bytes("stream input", stream->input.data, stream->input.len);
                return 0;
            }
        }
        if (stream->closed || stream->reset) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "stream=%lu closed before message (closed=%d reset=%d buffered=%lu)",
                (unsigned long)stream_id,
                stream->closed,
                stream->reset,
                (unsigned long)stream->input.len
            );
            if (stream->input.len != 0U)
                dump_bytes("partial stream input", stream->input.data, stream->input.len);
            return 0;
        }
        now = now_time(self);
        if (rex_time_reached(now, deadline)) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "timeout waiting for stream=%lu (timeout=%lu buffered=%lu)",
                (unsigned long)stream_id,
                (unsigned long)timeout_ms,
                (unsigned long)stream->input.len
            );
            return 0;
        }
        step = wait_ms(now, deadline);
        if (step > 50U)
            step = 50U;
        result = peer_pump(self, step);
        if (result < 0)
            return 0;
    }
}

static int read_stream_close(peer *self, rex_u32 stream_id, rex_u32 timeout_ms)
{
    rex_time deadline = after_ms(now_time(self), timeout_ms);

    for (;;) {
        peer_stream *stream = stream_slot(self, stream_id, 1);
        rex_time now = now_time(self);
        rex_u32 step;
        int result;

        if (stream != NULL && (stream->closed || stream->reset))
            return 1;
        if (rex_time_reached(now, deadline)) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "timeout waiting for stream=%lu to close (timeout=%lu buffered=%lu)",
                (unsigned long)stream_id,
                (unsigned long)timeout_ms,
                (unsigned long)(stream != NULL ? stream->input.len : 0U)
            );
            return 0;
        }
        step = wait_ms(now, deadline);
        if (step > 50U)
            step = 50U;
        result = peer_pump(self, step);
        if (result < 0)
            return 0;
    }
}

static int copy_text(char *out, rex_size capacity, rex_str value)
{
    if (capacity == 0U || value.len >= capacity)
        return 0;
    if (value.len != 0U)
        memcpy(out, value.data, value.len);
    out[value.len] = '\0';
    return 1;
}

static void dump_wire_error(peer *self, const char *file, int line, const char *what, rex_view body)
{
    rex_wire_ErrorReply error;
    rex_arena arena;

    rex_arena_init(&arena);
    memset(&error, 0, sizeof(error));
    if (rex_wire_ErrorReply_decode(body, &error, &arena, self->protocol_minor, NULL) == REX_OK) {
        failf_at(
            self,
            file,
            line,
            "%s: daemon error kind=\"%.*s\" code=\"%.*s\" message=\"%.*s\"",
            what,
            (int)error.kind.len,
            error.kind.data != NULL ? error.kind.data : "",
            (int)error.code.len,
            error.code.data != NULL ? error.code.data : "",
            (int)error.message.len,
            error.message.data != NULL ? error.message.data : ""
        );
    } else {
        failf_at(
            self,
            file,
            line,
            "%s: cannot decode daemon error body=%lu",
            what,
            (unsigned long)body.len
        );
    }
    rex_arena_reset(&arena);
    dump_bytes("error body", body.data, body.len);
}

static int send_exec_open(
    peer *self,
    const char *command,
    const char *workdir,
    const char *shell,
    rex_bool tty,
    rex_u32 *stream_id
)
{
    rex_wire_ExecOpen open;
    rex_buf body;

    *stream_id = 0U;
    if (!peer_open_stream(self, stream_id))
        return 0;
    memset(&open, 0, sizeof(open));
    open.kind = REX_WIRE_EXEC_OPEN_KIND_START;
    open.value.as_start.cmd = str_of(command);
    open.value.as_start.has_workdir = (workdir != NULL) ? REX_TRUE : REX_FALSE;
    if (workdir != NULL)
        open.value.as_start.workdir = str_of(workdir);
    open.value.as_start.has_shell = (shell != NULL) ? REX_TRUE : REX_FALSE;
    if (shell != NULL)
        open.value.as_start.shell = str_of(shell);
    open.value.as_start.tty = tty;
    open.value.as_start.has_login = REX_FALSE;
    rex_buf_init(&body);
    if (rex_wire_ExecOpen_write(&body, &open, self->protocol_minor, NULL) != REX_OK) {
        FAIL(self, "cannot encode ExecOpen");
        rex_buf_free(&body);
        return 0;
    }
    if (!peer_send(self, *stream_id, REX_MSG_EXEC_OPEN, &body)) {
        rex_buf_free(&body);
        return 0;
    }
    rex_buf_free(&body);
    return 1;
}

static int
read_exec_opened(peer *self, rex_u32 stream_id, char *session_id, rex_size session_capacity)
{
    rex_wire_ExecControlResponse opened;
    rex_arena arena;
    rex_buf body;
    rex_message_kind kind = REX_MSG_ERROR;
    int ok = 0;

    rex_buf_init(&body);
    if (!peer_read(self, stream_id, &kind, &body, PEER_EXEC_TIMEOUT_MS))
        goto done;
    if (kind != REX_MSG_EXEC_OPENED) {
        if (kind == REX_MSG_ERROR) {
            dump_wire_error(self, __FILE__, __LINE__, "open_exec", view_of(body.data, body.len));
        } else {
            CHECK_INT(self, "open_exec reply kind", REX_MSG_EXEC_OPENED, kind);
        }
        goto done;
    }
    rex_arena_init(&arena);
    memset(&opened, 0, sizeof(opened));
    if (rex_wire_ExecControlResponse_decode(
            view_of(body.data, body.len),
            &opened,
            &arena,
            self->protocol_minor,
            NULL
        )
        != REX_OK) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "cannot decode ExecOpened body=%lu",
            (unsigned long)body.len
        );
        dump_bytes("ExecOpened body", body.data, body.len);
        rex_arena_reset(&arena);
        goto done;
    }
    if (!copy_text(session_id, session_capacity, opened.daemon_session_id)) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "ExecOpened session id length=%lu capacity=%lu",
            (unsigned long)opened.daemon_session_id.len,
            (unsigned long)session_capacity
        );
        rex_arena_reset(&arena);
        goto done;
    }
    rex_arena_reset(&arena);
    ok = 1;

done:
    rex_buf_free(&body);
    return ok;
}

static int exec_release(peer *self, const char *session_id);
static int
exec_release_abandon_error(peer *self, const char *session_id, const char *expected_code);

static int open_exec_full(
    peer *self,
    const char *command,
    const char *workdir,
    const char *shell,
    rex_u32 *stream_id,
    char *session_id,
    rex_size session_capacity
)
{
    *stream_id = 0U;
    session_id[0] = '\0';
    if (!send_exec_open(self, command, workdir, shell, REX_FALSE, stream_id))
        return 0;
    if (!read_exec_opened(self, *stream_id, session_id, session_capacity))
        return 0;
    {
        peer *owner = self->daemon_owner != NULL ? self->daemon_owner : self;
        unsigned index;

        for (index = 0U; index < owner->tracked_session_count; ++index) {
            if (strcmp(owner->tracked_sessions[index], session_id) == 0)
                return 1;
        }
        if (owner->tracked_session_count >= PEER_TRACKED_SESSION_CAPACITY) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "tracked session capacity exceeded (%u)",
                PEER_TRACKED_SESSION_CAPACITY
            );
            return 0;
        }
        snprintf(
            owner->tracked_sessions[owner->tracked_session_count],
            sizeof(owner->tracked_sessions[owner->tracked_session_count]),
            "%s",
            session_id
        );
        ++owner->tracked_session_count;
    }
    return 1;
}

static void forget_tracked_session(peer *self, const char *session_id)
{
    peer *owner = self->daemon_owner != NULL ? self->daemon_owner : self;
    unsigned index;

    for (index = 0U; index < owner->tracked_session_count; ++index) {
        if (strcmp(owner->tracked_sessions[index], session_id) == 0) {
            --owner->tracked_session_count;
            if (index != owner->tracked_session_count) {
                memcpy(
                    owner->tracked_sessions[index],
                    owner->tracked_sessions[owner->tracked_session_count],
                    sizeof(owner->tracked_sessions[index])
                );
            }
            owner->tracked_sessions[owner->tracked_session_count][0] = '\0';
            return;
        }
    }
}

static int cleanup_tracked_sessions(peer *self)
{
    peer *owner = self->daemon_owner != NULL ? self->daemon_owner : self;

    capture_daemon_log(self);
    if (owner->daemon_exited) {
        /* Process exit is authoritative cleanup for its in-memory sessions. */
        owner->tracked_session_count = 0U;
        return 1;
    }
    while (owner->tracked_session_count != 0U) {
        char session_id[PEER_MAX_ID];

        snprintf(
            session_id,
            sizeof(session_id),
            "%s",
            owner->tracked_sessions[owner->tracked_session_count - 1U]
        );
        if (exec_release(self, session_id))
            continue;
        capture_daemon_log(self);
        if (owner->daemon_exited) {
            owner->tracked_session_count = 0U;
            return 1;
        }
        /* A test may have observed server-side expiry or release after losing
           its reply. Confirm that the recorded resource is already gone. */
        if (exec_release_abandon_error(self, session_id, "unknown_session")) {
            forget_tracked_session(self, session_id);
            continue;
        }
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "case cleanup could not release daemon session %s",
            session_id
        );
        return 0;
    }
    return 1;
}

static int open_exec(
    peer *self,
    const char *command,
    rex_u32 *stream_id,
    char *session_id,
    rex_size session_capacity
)
{
    return open_exec_full(self, command, NULL, NULL, stream_id, session_id, session_capacity);
}

static int resume_exec(
    peer *self,
    const char *session_id,
    rex_u64 from_offset,
    rex_u32 *stream_id,
    char *opened_id,
    rex_size opened_capacity
)
{
    rex_wire_ExecOpen open;
    rex_buf body;

    *stream_id = 0U;
    if (!peer_open_stream(self, stream_id))
        return 0;
    memset(&open, 0, sizeof(open));
    open.kind = REX_WIRE_EXEC_OPEN_KIND_RESUME;
    open.value.as_resume.daemon_session_id = str_of(session_id);
    open.value.as_resume.from_offset = from_offset;
    rex_buf_init(&body);
    if (rex_wire_ExecOpen_write(&body, &open, self->protocol_minor, NULL) != REX_OK) {
        FAIL(self, "cannot encode ExecResume");
        rex_buf_free(&body);
        return 0;
    }
    if (!peer_send(self, *stream_id, REX_MSG_EXEC_OPEN, &body)) {
        rex_buf_free(&body);
        return 0;
    }
    rex_buf_free(&body);
    return read_exec_opened(self, *stream_id, opened_id, opened_capacity);
}

static int read_error_code(peer *self, rex_u32 stream_id, char *code, rex_size capacity);

static int resume_exec_expect_error(peer *self, const char *session_id, const char *expected_code)
{
    rex_wire_ExecOpen open;
    rex_buf body;
    rex_u32 stream_id = 0U;
    char code[PEER_MAX_ID];
    int ok;

    if (!peer_open_stream(self, &stream_id))
        return 0;
    memset(&open, 0, sizeof(open));
    open.kind = REX_WIRE_EXEC_OPEN_KIND_RESUME;
    open.value.as_resume.daemon_session_id = str_of(session_id);
    open.value.as_resume.from_offset = 0U;
    rex_buf_init(&body);
    if (rex_wire_ExecOpen_write(&body, &open, self->protocol_minor, NULL) != REX_OK) {
        FAIL(self, "cannot encode ExecResume");
        rex_buf_free(&body);
        return 0;
    }
    if (!peer_send(self, stream_id, REX_MSG_EXEC_OPEN, &body)) {
        rex_buf_free(&body);
        return 0;
    }
    rex_buf_free(&body);
    ok = read_error_code(self, stream_id, code, sizeof(code));
    if (ok)
        ok = CHECK_TEXT(self, "resume error", expected_code, code);
    read_stream_close(self, stream_id, PEER_EXEC_TIMEOUT_MS);
    return ok;
}

static void peer_sleep(peer *self, rex_u32 ms)
{
    rex_time deadline = after_ms(now_time(self), ms);

    while (rex_time_before(now_time(self), deadline)) {
        rex_event event;
        rex_time now = now_time(self);
        rex_u32 step = wait_ms(now, deadline);
        if (step > 50U)
            step = 50U;

        memset(&event, 0, sizeof(event));
        (void)peer_loop_wait(self, self->loop, &event, step);
        drain_port(self);
    }
}

static int send_takeover(peer *self, rex_u32 stream_id)
{
    rex_wire_ExecTakeover takeover;
    rex_buf body;
    int ok;

    memset(&takeover, 0, sizeof(takeover));
    rex_buf_init(&body);
    ok = rex_wire_ExecTakeover_write(&body, &takeover, self->protocol_minor, NULL) == REX_OK
         && peer_send(self, stream_id, REX_MSG_EXEC_TAKEOVER, &body);
    rex_buf_free(&body);
    if (!ok)
        FAIL(self, "cannot send ExecTakeover");
    return ok;
}

/*
 * Collects ExecOutputChunks until the terminal message.  Returns 1 when a
 * terminal arrived. A wire Error sets error_code and records a test failure;
 * negative cases use read_error_code instead of silently skipping assertions.
 */
static int read_exec_result_from(
    peer *self,
    rex_u32 stream_id,
    rex_u64 base_offset,
    rex_buf *output,
    rex_wire_SourceTerminal *terminal,
    char *error_code,
    rex_size error_capacity
)
{
    rex_time deadline = after_ms(now_time(self), PEER_EXEC_TIMEOUT_MS);

    error_code[0] = '\0';
    for (;;) {
        rex_message_kind kind = REX_MSG_ERROR;
        rex_buf body;
        rex_time now = now_time(self);
        rex_u32 remaining;
        rex_arena arena;

        if (rex_time_reached(now, deadline)) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "timeout waiting for exec terminal on stream=%lu (timeout=%lu)",
                (unsigned long)stream_id,
                (unsigned long)PEER_EXEC_TIMEOUT_MS
            );
            return 0;
        }
        remaining = wait_ms(now, deadline);
        rex_buf_init(&body);
        if (!peer_read(self, stream_id, &kind, &body, remaining)) {
            rex_buf_free(&body);
            return 0;
        }
        rex_arena_init(&arena);

        if (kind == REX_MSG_REPLAY_INFO) {
            rex_wire_ReplayInfo replay;
            memset(&replay, 0, sizeof(replay));
            if (rex_wire_ReplayInfo_decode(
                    view_of(body.data, body.len),
                    &replay,
                    &arena,
                    self->protocol_minor,
                    NULL
                )
                != REX_OK) {
                failf_at(
                    self,
                    __FILE__,
                    __LINE__,
                    "cannot decode ReplayInfo body=%lu",
                    (unsigned long)body.len
                );
                dump_bytes("ReplayInfo body", body.data, body.len);
            }
        } else if (kind == REX_MSG_EXEC_OUTPUT_CHUNK) {
            rex_wire_ExecOutputChunk chunk;
            memset(&chunk, 0, sizeof(chunk));
            if (rex_wire_ExecOutputChunk_decode(
                    view_of(body.data, body.len),
                    &chunk,
                    &arena,
                    self->protocol_minor,
                    NULL
                )
                != REX_OK) {
                failf_at(
                    self,
                    __FILE__,
                    __LINE__,
                    "cannot decode ExecOutputChunk body=%lu",
                    (unsigned long)body.len
                );
                dump_bytes("ExecOutputChunk body", body.data, body.len);
            } else if (chunk.from_offset != base_offset + output->len) {
                failf_at(
                    self,
                    __FILE__,
                    __LINE__,
                    "output chunk offset %lu, expected %lu (chunk=%lu)",
                    (unsigned long)chunk.from_offset,
                    (unsigned long)(base_offset + output->len),
                    (unsigned long)chunk.text.len
                );
                dump_bytes("ExecOutputChunk body", body.data, body.len);
                rex_arena_reset(&arena);
                rex_buf_free(&body);
                return 0;
            } else if (rex_buf_append(output, chunk.text.data, chunk.text.len, NULL) != REX_OK) {
                failf_at(
                    self,
                    __FILE__,
                    __LINE__,
                    "cannot buffer exec output (chunk=%lu total=%lu)",
                    (unsigned long)chunk.text.len,
                    (unsigned long)output->len
                );
            }
        } else if (kind == REX_MSG_EXEC_PROGRESS) {
            /* Progress messages carry no data the peer needs. */
        } else if (kind == REX_MSG_EXEC_TERMINAL) {
            memset(terminal, 0, sizeof(*terminal));
            if (rex_wire_SourceTerminal_decode(
                    view_of(body.data, body.len),
                    terminal,
                    &arena,
                    self->protocol_minor,
                    NULL
                )
                != REX_OK) {
                failf_at(
                    self,
                    __FILE__,
                    __LINE__,
                    "cannot decode exec terminal body=%lu",
                    (unsigned long)body.len
                );
                dump_bytes("terminal body", body.data, body.len);
                rex_arena_reset(&arena);
                rex_buf_free(&body);
                return 0;
            }
            CHECK_INT(
                self,
                "terminal final offset",
                (long)(base_offset + output->len),
                (long)terminal->final_offset
            );
            rex_arena_reset(&arena);
            rex_buf_free(&body);
            return 1;
        } else if (kind == REX_MSG_ERROR) {
            rex_wire_ErrorReply error;
            memset(&error, 0, sizeof(error));
            if (rex_wire_ErrorReply_decode(
                    view_of(body.data, body.len),
                    &error,
                    &arena,
                    self->protocol_minor,
                    NULL
                )
                != REX_OK) {
                failf_at(
                    self,
                    __FILE__,
                    __LINE__,
                    "cannot decode exec error body=%lu",
                    (unsigned long)body.len
                );
                dump_bytes("exec error body", body.data, body.len);
            } else {
                if (!copy_text(error_code, error_capacity, error.code)) {
                    failf_at(
                        self,
                        __FILE__,
                        __LINE__,
                        "exec error code length=%lu capacity=%lu",
                        (unsigned long)error.code.len,
                        (unsigned long)error_capacity
                    );
                }
                dump_wire_error(
                    self,
                    __FILE__,
                    __LINE__,
                    "expected ExecTerminal",
                    view_of(body.data, body.len)
                );
            }
            rex_arena_reset(&arena);
            rex_buf_free(&body);
            return 0;
        } else {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "unexpected exec message kind=%lu body=%lu",
                (unsigned long)kind,
                (unsigned long)body.len
            );
            dump_bytes("unexpected body", body.data, body.len);
        }
        rex_arena_reset(&arena);
        rex_buf_free(&body);
    }
}

static int read_exec_result(
    peer *self,
    rex_u32 stream_id,
    rex_buf *output,
    rex_wire_SourceTerminal *terminal,
    char *error_code,
    rex_size error_capacity
)
{
    return read_exec_result_from(self, stream_id, 0U, output, terminal, error_code, error_capacity);
}

static int
send_control_stream(peer *self, rex_message_kind kind, rex_buf *body, rex_message_kind expected)
{
    rex_u32 stream_id = 0U;
    rex_message_kind reply = REX_MSG_ERROR;
    rex_buf reply_body;
    int ok = 0;

    if (!peer_open_stream(self, &stream_id))
        return 0;
    if (!peer_send(self, stream_id, kind, body))
        return 0;
    rex_buf_init(&reply_body);
    if (peer_read(self, stream_id, &reply, &reply_body, PEER_EXEC_TIMEOUT_MS)) {
        if (CHECK_INT(self, "control reply kind", expected, reply))
            ok = 1;
    }
    rex_buf_free(&reply_body);
    if (ok)
        read_stream_close(self, stream_id, PEER_EXEC_TIMEOUT_MS);
    return ok;
}

static int exec_stop(peer *self, const char *session_id)
{
    rex_wire_ExecStop stop;
    rex_buf body;
    int ok;

    memset(&stop, 0, sizeof(stop));
    stop.daemon_session_id = str_of(session_id);
    stop.cause = REX_WIRE_EXEC_CLOSE_CAUSE_STOPPED;
    rex_buf_init(&body);
    ok = rex_wire_ExecStop_write(&body, &stop, self->protocol_minor, NULL) == REX_OK
         && send_control_stream(self, REX_MSG_EXEC_STOP, &body, REX_MSG_EXEC_STOPPED);
    rex_buf_free(&body);
    return ok;
}

static int exec_release(peer *self, const char *session_id)
{
    rex_wire_ExecRelease release;
    rex_buf body;
    int ok;

    memset(&release, 0, sizeof(release));
    release.daemon_session_id = str_of(session_id);
    release.mode.kind = REX_WIRE_EXEC_RELEASE_MODE_KIND_ABANDON;
    release.mode.value.as_abandon = REX_WIRE_EXEC_CLOSE_CAUSE_ABANDONED;
    rex_buf_init(&body);
    ok = rex_wire_ExecRelease_write(&body, &release, self->protocol_minor, NULL) == REX_OK
         && send_control_stream(self, REX_MSG_EXEC_RELEASE, &body, REX_MSG_EXEC_RELEASED);
    rex_buf_free(&body);
    if (ok)
        forget_tracked_session(self, session_id);
    return ok;
}

static int read_error_code(peer *self, rex_u32 stream_id, char *code, rex_size capacity);

static int exec_release_abandon_error(peer *self, const char *session_id, const char *expected_code)
{
    rex_wire_ExecRelease release;
    rex_buf body;
    rex_u32 stream_id = 0U;
    char code[PEER_MAX_ID];
    int ok = 0;

    memset(&release, 0, sizeof(release));
    release.daemon_session_id = str_of(session_id);
    release.mode.kind = REX_WIRE_EXEC_RELEASE_MODE_KIND_ABANDON;
    release.mode.value.as_abandon = REX_WIRE_EXEC_CLOSE_CAUSE_ABANDONED;
    rex_buf_init(&body);
    if (rex_wire_ExecRelease_write(&body, &release, self->protocol_minor, NULL) == REX_OK
        && peer_open_stream(self, &stream_id)
        && peer_send(self, stream_id, REX_MSG_EXEC_RELEASE, &body)
        && read_error_code(self, stream_id, code, sizeof(code)))
        ok = CHECK_TEXT(self, "abandon release error", expected_code, code);
    rex_buf_free(&body);
    if (ok && strcmp(expected_code, "unknown_session") == 0)
        forget_tracked_session(self, session_id);
    return ok;
}

static int exec_abandon_open(peer *self, const char *session_id, rex_u32 *stream_id)
{
    rex_wire_ExecRelease release;
    rex_buf body;
    int ok;

    memset(&release, 0, sizeof(release));
    release.daemon_session_id = str_of(session_id);
    release.mode.kind = REX_WIRE_EXEC_RELEASE_MODE_KIND_ABANDON;
    release.mode.value.as_abandon = REX_WIRE_EXEC_CLOSE_CAUSE_ABANDONED;
    rex_buf_init(&body);
    ok = rex_wire_ExecRelease_write(&body, &release, self->protocol_minor, NULL) == REX_OK
         && peer_open_stream(self, stream_id)
         && peer_send(self, *stream_id, REX_MSG_EXEC_RELEASE, &body);
    rex_buf_free(&body);
    if (!ok)
        FAIL(self, "cannot send an abandon request");
    return ok;
}

static int read_released(peer *self, rex_u32 stream_id, const char *session_id)
{
    rex_message_kind reply = REX_MSG_ERROR;
    rex_buf body;
    int ok = 0;

    rex_buf_init(&body);
    if (peer_read(self, stream_id, &reply, &body, PEER_EXEC_TIMEOUT_MS))
        ok = CHECK_INT(self, "abandon reply kind", REX_MSG_EXEC_RELEASED, reply);
    rex_buf_free(&body);
    if (ok)
        read_stream_close(self, stream_id, PEER_EXEC_TIMEOUT_MS);
    if (ok)
        forget_tracked_session(self, session_id);
    return ok;
}

static int exec_stop_unknown(peer *self, const char *session_id)
{
    rex_wire_ExecStop stop;
    rex_buf body;
    rex_u32 stream_id = 0U;
    char code[PEER_MAX_ID];
    int ok = 0;

    memset(&stop, 0, sizeof(stop));
    stop.daemon_session_id = str_of(session_id);
    stop.cause = REX_WIRE_EXEC_CLOSE_CAUSE_STOPPED;
    rex_buf_init(&body);
    if (rex_wire_ExecStop_write(&body, &stop, self->protocol_minor, NULL) == REX_OK
        && peer_open_stream(self, &stream_id)
        && peer_send(self, stream_id, REX_MSG_EXEC_STOP, &body)
        && read_error_code(self, stream_id, code, sizeof(code)))
        ok = CHECK_TEXT(self, "abandoned stop error", "unknown_session", code);
    rex_buf_free(&body);
    if (ok)
        forget_tracked_session(self, session_id);
    return ok;
}

static int exec_release_committed(peer *self, const char *session_id, rex_u64 final_offset)
{
    rex_wire_ExecRelease release;
    rex_buf body;
    int ok;

    memset(&release, 0, sizeof(release));
    release.daemon_session_id = str_of(session_id);
    release.mode.kind = REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED;
    release.mode.value.as_committed = final_offset;
    rex_buf_init(&body);
    ok = rex_wire_ExecRelease_write(&body, &release, self->protocol_minor, NULL) == REX_OK
         && send_control_stream(self, REX_MSG_EXEC_RELEASE, &body, REX_MSG_EXEC_RELEASED);
    rex_buf_free(&body);
    if (ok)
        forget_tracked_session(self, session_id);
    return ok;
}

static int exec_release_committed_error(
    peer *self,
    const char *session_id,
    rex_u64 final_offset,
    const char *expected_code
)
{
    rex_wire_ExecRelease release;
    rex_buf body;
    rex_u32 stream_id = 0U;
    char code[PEER_MAX_ID];
    int ok = 0;

    memset(&release, 0, sizeof(release));
    release.daemon_session_id = str_of(session_id);
    release.mode.kind = REX_WIRE_EXEC_RELEASE_MODE_KIND_COMMITTED;
    release.mode.value.as_committed = final_offset;
    rex_buf_init(&body);
    if (rex_wire_ExecRelease_write(&body, &release, self->protocol_minor, NULL) == REX_OK
        && peer_open_stream(self, &stream_id)
        && peer_send(self, stream_id, REX_MSG_EXEC_RELEASE, &body)
        && read_error_code(self, stream_id, code, sizeof(code)))
        ok = CHECK_TEXT(self, "committed release error", expected_code, code);
    rex_buf_free(&body);
    if (ok && strcmp(expected_code, "unknown_session") == 0)
        forget_tracked_session(self, session_id);
    return ok;
}

static int open_input(peer *self, const char *session_id, rex_u64 content_bytes, rex_u32 *stream_id)
{
    rex_wire_ExecWriteStart start;
    rex_buf body;
    int ok;

    memset(&start, 0, sizeof(start));
    start.daemon_session_id = str_of(session_id);
    start.content_bytes = content_bytes;
    start.has_pty_size = REX_FALSE;
    rex_buf_init(&body);
    ok = rex_wire_ExecWriteStart_write(&body, &start, self->protocol_minor, NULL) == REX_OK
         && peer_open_stream(self, stream_id)
         && peer_send(self, *stream_id, REX_MSG_EXEC_WRITE_START, &body);
    rex_buf_free(&body);
    if (!ok)
        FAIL(self, "cannot open an exec input stream");
    return ok;
}

static int send_raw_data(peer *self, rex_u32 stream_id, const void *data, rex_size len)
{
    rex_buf body;
    int ok;

    rex_buf_init(&body);
    ok = rex_buf_append(&body, data, len, NULL) == REX_OK
         && peer_send(self, stream_id, REX_MSG_RAW_DATA, &body);
    rex_buf_free(&body);
    if (!ok)
        FAIL(self, "cannot send raw exec input");
    return ok;
}

static int read_error_code(peer *self, rex_u32 stream_id, char *code, rex_size capacity)
{
    rex_message_kind kind = REX_MSG_ERROR;
    rex_buf body;
    rex_wire_ErrorReply error;
    rex_arena arena;
    int ok = 0;

    code[0] = '\0';
    rex_buf_init(&body);
    if (!peer_read(self, stream_id, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        return 0;
    }
    if (kind != REX_MSG_ERROR) {
        CHECK_INT(self, "error reply kind", REX_MSG_ERROR, kind);
        dump_bytes("error reply body", body.data, body.len);
        rex_buf_free(&body);
        return 0;
    }
    rex_arena_init(&arena);
    memset(&error, 0, sizeof(error));
    if (rex_wire_ErrorReply_decode(
            view_of(body.data, body.len),
            &error,
            &arena,
            self->protocol_minor,
            NULL
        ) == REX_OK
        && copy_text(code, capacity, error.code)) {
        ok = 1;
    } else {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "cannot decode Error body=%lu code_length=%lu capacity=%lu",
            (unsigned long)body.len,
            (unsigned long)error.code.len,
            (unsigned long)capacity
        );
        dump_bytes("Error body", body.data, body.len);
    }
    rex_arena_reset(&arena);
    rex_buf_free(&body);
    return ok;
}

static int open_exec_expect_error(
    peer *self,
    const char *command,
    const char *workdir,
    const char *shell,
    rex_bool tty,
    const char *expected_code
)
{
    rex_u32 stream_id = 0U;
    char code[PEER_MAX_ID];
    int ok = 0;

    if (!send_exec_open(self, command, workdir, shell, tty, &stream_id))
        return 0;
    if (read_error_code(self, stream_id, code, sizeof(code)))
        ok = CHECK_TEXT(self, "exec open error", expected_code, code);
    read_stream_close(self, stream_id, PEER_EXEC_TIMEOUT_MS);
    return ok;
}

static void open_resume_expect_error(peer *self)
{
    rex_wire_ExecOpen open;
    rex_buf body;
    rex_u32 stream_id = 0U;
    char code[PEER_MAX_ID];

    if (!peer_open_stream(self, &stream_id))
        return;
    memset(&open, 0, sizeof(open));
    open.kind = REX_WIRE_EXEC_OPEN_KIND_RESUME;
    open.value.as_resume.daemon_session_id = str_of("00000000-0000-4000-8000-0000000000c3");
    open.value.as_resume.from_offset = 0U;
    rex_buf_init(&body);
    if (rex_wire_ExecOpen_write(&body, &open, self->protocol_minor, NULL) != REX_OK) {
        FAIL(self, "cannot encode ExecResume");
        rex_buf_free(&body);
        return;
    }
    if (!peer_send(self, stream_id, REX_MSG_EXEC_OPEN, &body)) {
        rex_buf_free(&body);
        return;
    }
    rex_buf_free(&body);
    if (read_error_code(self, stream_id, code, sizeof(code)))
        CHECK_TEXT(self, "resume rejected", "unknown_session", code);
    read_stream_close(self, stream_id, PEER_EXEC_TIMEOUT_MS);
}

static int
expect_write_response(peer *self, rex_u32 stream_id, const char *session_id, const char *label)
{
    rex_message_kind kind = REX_MSG_ERROR;
    rex_buf body;
    rex_wire_ExecControlResponse response;
    rex_arena arena;
    char response_id[PEER_MAX_ID];
    int ok = 0;

    response_id[0] = '\0';
    rex_buf_init(&body);
    if (!peer_read(self, stream_id, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        return 0;
    }
    if (kind != REX_MSG_EXEC_WRITE_RESPONSE) {
        CHECK_INT(self, label, REX_MSG_EXEC_WRITE_RESPONSE, kind);
        rex_buf_free(&body);
        return 0;
    }
    rex_arena_init(&arena);
    memset(&response, 0, sizeof(response));
    if (rex_wire_ExecControlResponse_decode(
            view_of(body.data, body.len),
            &response,
            &arena,
            self->protocol_minor,
            NULL
        ) == REX_OK
        && copy_text(response_id, sizeof(response_id), response.daemon_session_id)) {
        ok = CHECK_TEXT(self, label, session_id, response_id);
    } else {
        failf_at(self, __FILE__, __LINE__, "%s: cannot decode response", label);
    }
    rex_arena_reset(&arena);
    rex_buf_free(&body);
    return ok;
}

static int run_exec(
    peer *self,
    const char *command,
    const char *workdir,
    const char *shell,
    rex_buf *output,
    rex_wire_SourceTerminal *terminal,
    char *error_code,
    rex_size error_capacity
)
{
    rex_u32 stream_id = 0U;
    char session_id[PEER_MAX_ID];
    int ok;

    rex_buf_init(output);
    if (!open_exec_full(self, command, workdir, shell, &stream_id, session_id, sizeof(session_id)))
        return 0;
    ok = send_takeover(self, stream_id)
         && read_exec_result(self, stream_id, output, terminal, error_code, error_capacity);
    exec_release(self, session_id);
    return ok;
}

static void test_exec_output_and_exit(peer *self)
{
    rex_u32 stream_id = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (!open_exec(self, "echo c89-peer-ok", &stream_id, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, stream_id))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, stream_id, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    CHECK_CONTAINS(self, "echo output", &output, "c89-peer-ok");
    CHECK_EXIT(self, "echo result", &terminal, 0);
    rex_buf_free(&output);
    exec_release(self, session_id);
}

static void test_config_workdir(peer *self)
{
    rex_u32 stream_id = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    const char *command = self->environment.os2 ? "cd" : "pwd";

    if (!open_exec(self, command, &stream_id, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, stream_id))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, stream_id, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    CHECK_CONTAINS(self, "config workdir", &output, CONFIG_WORKDIR_NAME);
    CHECK_EXCLUDES(self, "config workdir override", &output, REQUEST_WORKDIR_NAME);
    CHECK_EXIT(self, "config workdir result", &terminal, 0);
    rex_buf_free(&output);
    exec_release(self, session_id);
}

static void test_request_workdir(peer *self)
{
    rex_u32 stream_id = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    const char *command = self->environment.os2 ? "cd" : "pwd";

    if (!open_exec_full(
            self,
            command,
            self->request_workdir,
            NULL,
            &stream_id,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, stream_id))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, stream_id, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    CHECK_CONTAINS(self, "request workdir", &output, REQUEST_WORKDIR_NAME);
    CHECK_EXCLUDES(self, "request workdir wins", &output, CONFIG_WORKDIR_NAME);
    CHECK_EXIT(self, "request workdir result", &terminal, 0);
    rex_buf_free(&output);
    exec_release(self, session_id);
}

static void test_config_shell(peer *self)
{
    rex_u32 stream_id = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (!open_exec(
            self,
            "echo c89-shell-probe c89-peer-command",
            &stream_id,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, stream_id))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, stream_id, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    /* The POSIX wrapper distinguishes configured shell from the /bin/sh fallback. */
#if !defined(REX_PLATFORM_OS2)
    CHECK_CONTAINS(self, "config shell marker", &output, "c89-peer-config-shell");
#endif
    CHECK_CONTAINS(self, "config shell command", &output, "c89-peer-command");
    CHECK_EXIT(self, "config shell result", &terminal, 0);
    rex_buf_free(&output);
    exec_release(self, session_id);
}

static void test_request_shell(peer *self)
{
    rex_u32 stream_id = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (!open_exec_full(
            self,
            "echo c89-peer-request-shell",
            NULL,
            self->environment.shell,
            &stream_id,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, stream_id))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, stream_id, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    CHECK_CONTAINS(self, "request shell", &output, "c89-peer-request-shell");
#if !defined(REX_PLATFORM_OS2)
    CHECK_EXCLUDES(self, "request shell wins", &output, "c89-peer-config-shell");
#endif
    CHECK_EXIT(self, "request shell result", &terminal, 0);
    rex_buf_free(&output);
    exec_release(self, session_id);
}

static void test_utf8_roundtrip(peer *self)
{
    char command[64];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (self->utf8_probe[0] == '\0') {
        case_skip(self, "no representable probe");
        return;
    }
    snprintf(command, sizeof(command), "echo %s", self->utf8_probe);
    if (!run_exec(self, command, NULL, NULL, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    CHECK_CONTAINS(self, "utf8 roundtrip", &output, self->utf8_probe);
    CHECK_EXIT(self, "utf8 roundtrip result", &terminal, 0);
    rex_buf_free(&output);
}

static void test_invalid_utf8_input(peer *self)
{
    open_exec_expect_error(self, "echo \xc3", NULL, NULL, REX_FALSE, "bad_request");
}

static void test_output_high_bytes(peer *self)
{
    char command[PEER_PATH_BYTES * 2U];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    snprintf(command, sizeof(command), "%s --raw-bytes", self->environment.self_command);
    if (!run_exec(self, command, NULL, NULL, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    CHECK_CONTAINS(self, "raw output marker", &output, "c89-raw-start");
    CHECK_CONTAINS(self, "raw output end marker", &output, "c89-raw-end");
    CHECK_INT(self, "raw output is valid utf8", 1, utf8_valid(&output));
    CHECK_EXIT(self, "raw output result", &terminal, 0);
    rex_buf_free(&output);
}

static void test_binary_output_is_utf8(peer *self)
{
    static const rex_u8 expected[] = {0xEFU, 0xBFU, 0xBDU, 0x00U, 0xE2U, 0x82U, 0xACU};
    static const rex_u8 raw[] = {0xFFU, 0x00U, 0xE2U, 0x82U, 0xACU};
    char path[PEER_PATH_BYTES];
    char command[64];
    FILE *file;
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    const rex_u8 *expected_bytes = expected;
    rex_size expected_len = sizeof(expected);
#if defined(REX_PLATFORM_OS2)
    rex_buf converted;
    rex_buf carry;
#endif
    char separator = self->environment.os2 ? '\\' : '/';

    if (!case_path(self, self->request_workdir, "C89BIN.BIN", separator, path, sizeof(path)))
        return;
    file = fopen(path, "wb");
    if (file == NULL) {
        case_setup_fail(self, "cannot open binary output fixture");
        return;
    }
    {
        int write_ok = fwrite(raw, 1U, sizeof(raw), file) == sizeof(raw);

        if (fclose(file) != 0)
            write_ok = 0;
        if (!write_ok) {
            remove(path);
            case_setup_fail(self, "cannot prepare binary output fixture");
            return;
        }
    }
#if defined(REX_PLATFORM_OS2)
    {
        rex_encoding *encoding = NULL;
        rex_error error;

        rex_buf_init(&converted);
        rex_buf_init(&carry);
        rex_error_clear(&error);
        if (rex_encoding_create(&encoding, &error) != REX_OK
            || rex_encoding_output(
                   encoding,
                   raw,
                   sizeof(raw),
                   &carry,
                   &converted,
                   REX_TRUE,
                   NULL,
                   &error
               ) != REX_OK) {
            if (encoding != NULL)
                rex_encoding_destroy(encoding);
            rex_buf_free(&carry);
            rex_buf_free(&converted);
            remove(path);
            case_setup_fail(self, "cannot build native binary output expectation");
            return;
        }
        rex_encoding_destroy(encoding);
        rex_buf_free(&carry);
        expected_bytes = (const rex_u8 *)converted.data;
        expected_len = converted.len;
    }
#endif
    snprintf(command, sizeof(command), "%s C89BIN.BIN", self->environment.os2 ? "type" : "cat");
    if (!run_exec(
            self,
            command,
            self->request_workdir,
            NULL,
            &output,
            &terminal,
            error_code,
            sizeof(error_code)
        )) {
#if defined(REX_PLATFORM_OS2)
        rex_buf_free(&converted);
#endif
        remove(path);
        rex_buf_free(&output);
        return;
    }
    CHECK_INT(self, "binary output replacement length", expected_len, output.len);
    if (output.len == expected_len)
        CHECK_INT(
            self,
            "binary output replacement bytes",
            0,
            memcmp(output.data, expected_bytes, expected_len)
        );
    CHECK_EXIT(self, "binary output result", &terminal, 0);
    rex_buf_free(&output);
#if defined(REX_PLATFORM_OS2)
    rex_buf_free(&converted);
#endif
    remove(path);
}

static void check_child_environment(peer *self, const rex_buf *output, const char *name)
{
    char expected[512];
    const char *value = self->environment.os2 ? "C.UTF-8" : getenv(name);

    if (value == NULL)
        value = "<unset>";
    snprintf(expected, sizeof(expected), "%s=%s", name, value);
    CHECK_CONTAINS(self, name, output, expected);
}

static void test_child_locale(peer *self)
{
    char command[PEER_PATH_BYTES * 2U];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    snprintf(command, sizeof(command), "\"%s\" --print-locale", self->environment.self_command);
    if (!run_exec(self, command, NULL, NULL, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    check_child_environment(self, &output, "LANG");
    check_child_environment(self, &output, "LC_CTYPE");
    check_child_environment(self, &output, "LC_ALL");
    CHECK_EXIT(self, "locale result", &terminal, 0);
    rex_buf_free(&output);
}

static void test_workdir_slash(peer *self)
{
    char slashy[PEER_PATH_BYTES];
    rex_size index;
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    snprintf(slashy, sizeof(slashy), "%s", self->request_workdir);
    for (index = 0U; slashy[index] != '\0'; ++index) {
        if (slashy[index] == '\\')
            slashy[index] = '/';
    }
    if (!run_exec(
            self,
            self->environment.os2 ? "cd" : "pwd",
            slashy,
            NULL,
            &output,
            &terminal,
            error_code,
            sizeof(error_code)
        )) {
        rex_buf_free(&output);
        return;
    }
    CHECK_CONTAINS(self, "slash workdir", &output, REQUEST_WORKDIR_NAME);
    CHECK_EXCLUDES(self, "slash workdir override", &output, CONFIG_WORKDIR_NAME);
    CHECK_EXIT(self, "slash workdir result", &terminal, 0);
    rex_buf_free(&output);
}

static void test_encoding_api(peer *self)
{
#if defined(REX_PLATFORM_OS2)
    rex_encoding *encoding = NULL;
    rex_error error;
    char *ascii = NULL;
    char *converted = NULL;
    rex_buf carry;
    rex_buf output;
    rex_result result;
    rex_size converted_len;
    int roundtrip_ok = 0;

    if (self->utf8_probe[0] == '\0') {
        case_skip(self, "no representable probe");
        return;
    }
    rex_error_clear(&error);
    result = rex_encoding_input("plain-ascii", &ascii, &error);
    CHECK_INT(self, "encoding ascii result", REX_OK, result);
    CHECK_TEXT(self, "encoding ascii text", "plain-ascii", (ascii != NULL) ? ascii : "");
    free(ascii);

    /* A failed conversion must leave the output cleared. */
    converted = (char *)1;
    result = rex_encoding_input("\xc3", &converted, &error);
    CHECK_INT(self, "invalid utf8 rejected", 1, result != REX_OK);
    CHECK_INT(self, "invalid utf8 output", 1, converted == NULL);

    result = rex_encoding_input(self->utf8_probe, &converted, &error);
    CHECK_INT(self, "probe conversion", REX_OK, result);
    if (result == REX_OK && converted != NULL) {
        converted_len = strlen(converted);
        CHECK_INT(self, "probe is not utf8", 1, converted_len != 0U);
        result = rex_encoding_create(&encoding, &error);
        CHECK_INT(self, "encoding create", REX_OK, result);
        if (encoding != NULL) {
            rex_buf_init(&carry);
            rex_buf_init(&output);
            result = rex_encoding_output(
                encoding,
                converted,
                1U,
                &carry,
                &output,
                REX_FALSE,
                NULL,
                &error
            );
            if (result == REX_OK) {
                result = rex_encoding_output(
                    encoding,
                    converted + 1U,
                    converted_len - 1U,
                    &carry,
                    &output,
                    REX_TRUE,
                    NULL,
                    &error
                );
            }
            if (result == REX_OK) {
                roundtrip_ok = output.len == strlen(self->utf8_probe)
                               && memcmp(output.data, self->utf8_probe, output.len) == 0;
            }
            CHECK_INT(self, "encoding roundtrip", 1, roundtrip_ok);
            if (rex_encoding_is_identity(encoding)) {
                static const rex_u8 invalid[] = {0xFFU};
                static const rex_u8 split[] = {0x00U, 0xE2U, 0x82U};
                static const rex_u8 tail[] = {0xACU};
                static const rex_u8 expected[] = {0xEFU, 0xBFU, 0xBDU, 0x00U, 0xE2U, 0x82U, 0xACU};

                rex_buf_clear(&carry);
                rex_buf_clear(&output);
                result = rex_encoding_output(
                    encoding,
                    invalid,
                    sizeof(invalid),
                    &carry,
                    &output,
                    REX_FALSE,
                    NULL,
                    &error
                );
                if (result == REX_OK) {
                    result = rex_encoding_output(
                        encoding,
                        split,
                        sizeof(split),
                        &carry,
                        &output,
                        REX_FALSE,
                        NULL,
                        &error
                    );
                }
                if (result == REX_OK) {
                    result = rex_encoding_output(
                        encoding,
                        tail,
                        sizeof(tail),
                        &carry,
                        &output,
                        REX_TRUE,
                        NULL,
                        &error
                    );
                }
                CHECK_INT(self, "identity binary output result", REX_OK, result);
                CHECK_INT(self, "identity binary output length", sizeof(expected), output.len);
                if (output.len == sizeof(expected))
                    CHECK_INT(
                        self,
                        "identity binary output bytes",
                        0,
                        memcmp(output.data, expected, sizeof(expected))
                    );
            }
            {
                char junk[128];
                rex_size index2;
                unsigned pass;

                for (index2 = 0U; index2 < (rex_size)sizeof(junk); ++index2)
                    junk[index2] = (char)(0x80U + index2);
                rex_buf_clear(&carry);
                rex_buf_clear(&output);
                for (pass = 0U; pass < 4U; ++pass) {
                    result = rex_encoding_output(
                        encoding,
                        junk,
                        (rex_size)sizeof(junk),
                        &carry,
                        &output,
                        REX_FALSE,
                        NULL,
                        &error
                    );
                    CHECK_INT(self, "raw output result", REX_OK, result);
                    CHECK_INT(self, "raw carry bounded", 1, carry.len <= 16U);
                    if (result != REX_OK)
                        break;
                }
                result = rex_encoding_output(
                    encoding,
                    junk,
                    0U,
                    &carry,
                    &output,
                    REX_TRUE,
                    NULL,
                    &error
                );
                CHECK_INT(self, "raw flush result", REX_OK, result);
                CHECK_INT(self, "raw output valid utf8", 1, utf8_valid(&output));
            }
            rex_buf_free(&output);
            rex_buf_free(&carry);
            rex_encoding_destroy(encoding);
        }
        free(converted);
    }
#else
    case_skip(self, "OS/2 only");
#endif
}

static void test_empty_poll(peer *self)
{
    rex_u32 exec_stream = 0U;
    rex_u32 input_stream = 0U;
    char session_id[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!open_input(self, session_id, 0U, &input_stream))
        goto cleanup;
    if (!peer_finish(self, input_stream))
        goto cleanup;
    expect_write_response(self, input_stream, session_id, "empty poll session id");

cleanup:
    exec_release(self, session_id);
}

static void test_large_output(peer *self)
{
    static const char pattern[] = "0123456789abcdef";
    char command[PEER_PATH_BYTES * 2U];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    rex_size index;
    int pattern_ok = 1;

    snprintf(
        command,
        sizeof(command),
        "%s --bytes %u",
        self->environment.self_command,
        (unsigned)PEER_LARGE_BYTES
    );
    if (!run_exec(self, command, NULL, NULL, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    CHECK_INT(self, "large output length", PEER_LARGE_BYTES, output.len);
    for (index = 0U; index < output.len; ++index) {
        if (output.data[index] != (rex_u8)pattern[index % 16U]) {
            pattern_ok = 0;
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "large output mismatch at %lu",
                (unsigned long)index
            );
            break;
        }
    }
    CHECK_INT(self, "large output pattern", 1, pattern_ok);
    CHECK_EXIT(self, "large output result", &terminal, 0);
    rex_buf_free(&output);
}

static void test_two_sessions(peer *self)
{
    static const char pattern[] = "0123456789abcdef";
    char command[PEER_PATH_BYTES * 2U];
    rex_u32 heavy_stream = 0U;
    rex_u32 light_stream = 0U;
    char heavy_id[PEER_MAX_ID];
    char light_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    rex_size index;
    int pattern_ok = 1;

    snprintf(
        command,
        sizeof(command),
        "%s --bytes %u",
        self->environment.self_command,
        (unsigned)PEER_LARGE_BYTES
    );
    if (!open_exec(self, command, &heavy_stream, heavy_id, sizeof(heavy_id)))
        return;
    if (!send_takeover(self, heavy_stream))
        return;
    if (!open_exec(self, "echo c89-two-sessions", &light_stream, light_id, sizeof(light_id))) {
        exec_release(self, heavy_id);
        return;
    }
    if (!send_takeover(self, light_stream)) {
        exec_release(self, light_id);
        exec_release(self, heavy_id);
        return;
    }
    rex_buf_init(&output);
    if (read_exec_result(self, light_stream, &output, &terminal, error_code, sizeof(error_code))) {
        CHECK_CONTAINS(self, "second session", &output, "c89-two-sessions");
        CHECK_EXIT(self, "second session result", &terminal, 0);
    }
    rex_buf_free(&output);

    rex_buf_init(&output);
    if (read_exec_result(self, heavy_stream, &output, &terminal, error_code, sizeof(error_code))) {
        CHECK_INT(self, "two sessions large length", PEER_LARGE_BYTES, output.len);
        for (index = 0U; index < output.len; ++index) {
            if (output.data[index] != (rex_u8)pattern[index % 16U]) {
                pattern_ok = 0;
                failf_at(
                    self,
                    __FILE__,
                    __LINE__,
                    "two sessions mismatch at %lu",
                    (unsigned long)index
                );
                break;
            }
        }
        CHECK_INT(self, "two sessions pattern", 1, pattern_ok);
        CHECK_EXIT(self, "two sessions large result", &terminal, 0);
    }
    rex_buf_free(&output);
    exec_release(self, light_id);
    exec_release(self, heavy_id);
}

static void test_bad_shell(peer *self)
{
    open_exec_expect_error(
        self,
        "echo c89-bad-shell",
        NULL,
        "c89-no-such-shell",
        REX_FALSE,
        "bad_request"
    );
}

static void test_bad_workdir(peer *self)
{
    open_exec_expect_error(
        self,
        "echo c89-bad-workdir",
        "/c89-no-such-workdir",
        NULL,
        REX_FALSE,
        "bad_request"
    );
}

static void test_tty_rejected(peer *self)
{
    open_exec_expect_error(self, "echo c89-tty", NULL, NULL, REX_TRUE, "tty_unsupported");
}

static void test_resume_rejected(peer *self)
{
    open_resume_expect_error(self);
}

static int
check_pattern_range(peer *self, const char *label, const rex_u8 *data, rex_size len, rex_u64 base)
{
    static const char pattern[] = "0123456789abcdef";
    rex_size index;

    for (index = 0U; index < len; ++index) {
        rex_u64 absolute = base + (rex_u64)index;

        if (data[index] != (rex_u8)pattern[absolute % 16U]) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "%s pattern mismatch at offset %lu",
                label,
                (unsigned long)absolute
            );
            return 0;
        }
    }
    return 1;
}

static void test_output_reset_detaches_session(peer *self)
{
    rex_u32 first_stream = 0U;
    rex_u32 stream = 0U;
    char session_id[PEER_MAX_ID];
    char opened_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (self->environment.os2)
        return;
    if (!open_exec(
            self,
            "printf c89-reset-before; sleep 2; printf c89-reset-after",
            &first_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, first_stream))
        return;
    if (!wait_output(self, first_stream, "c89-reset-before", PEER_EXEC_TIMEOUT_MS)) {
        CHECK_INT(self, "reset detach saw initial output", 1, 0);
        return;
    }
    if (!peer_reset(self, first_stream))
        return;
    peer_pump(self, 100U);
    if (!resume_exec(self, session_id, 0U, &stream, opened_id, sizeof(opened_id)))
        return;
    CHECK_TEXT(self, "reset detach session id", session_id, opened_id);
    rex_buf_init(&output);
    if (read_exec_result(self, stream, &output, &terminal, error_code, sizeof(error_code))) {
        CHECK_CONTAINS(self, "reset detach before", &output, "c89-reset-before");
        CHECK_CONTAINS(self, "reset detach after", &output, "c89-reset-after");
        exec_release_committed(self, session_id, terminal.final_offset);
    }
    rex_buf_free(&output);
}

static void test_resume_replay(peer *self)
{
    char command[PEER_PATH_BYTES * 2U];
    rex_u32 first_stream = 0U;
    rex_u32 stream = 0U;
    char session_id[PEER_MAX_ID];
    char opened_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    snprintf(
        command,
        sizeof(command),
        "%s --bytes %u",
        self->environment.self_command,
        (unsigned)PEER_RESUME_BYTES
    );
    if (!open_exec(self, command, &first_stream, session_id, sizeof(session_id)))
        return;
    if (!peer_finish(self, first_stream))
        return;
    if (!resume_exec(self, session_id, 0U, &stream, opened_id, sizeof(opened_id)))
        return;
    CHECK_TEXT(self, "resume session id", session_id, opened_id);
    rex_buf_init(&output);
    if (read_exec_result(self, stream, &output, &terminal, error_code, sizeof(error_code))) {
        CHECK_INT(self, "resume output length", PEER_RESUME_BYTES, output.len);
        check_pattern_range(self, "resume replay", (const rex_u8 *)output.data, output.len, 0U);
        exec_release_committed(self, session_id, terminal.final_offset);
    }
    rex_buf_free(&output);
}

static void test_resume_terminal_replay(peer *self)
{
    const rex_u64 from_offset = PEER_RESUME_BYTES / 2U;
    char command[PEER_PATH_BYTES * 2U];
    rex_u32 first_stream = 0U;
    rex_u32 stream = 0U;
    char session_id[PEER_MAX_ID];
    char opened_id[PEER_MAX_ID];
    rex_buf output;
    rex_buf tail;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    snprintf(
        command,
        sizeof(command),
        "%s --bytes %u",
        self->environment.self_command,
        (unsigned)PEER_RESUME_BYTES
    );
    if (!open_exec(self, command, &first_stream, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, first_stream))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, first_stream, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    rex_buf_free(&output);
    if (!resume_exec(self, session_id, from_offset, &stream, opened_id, sizeof(opened_id)))
        return;
    CHECK_TEXT(self, "resume terminal session id", session_id, opened_id);
    rex_buf_init(&tail);
    if (read_exec_result_from(
            self,
            stream,
            from_offset,
            &tail,
            &terminal,
            error_code,
            sizeof(error_code)
        )) {
        CHECK_INT(
            self,
            "resume terminal tail length",
            (long)(PEER_RESUME_BYTES - from_offset),
            (long)tail.len
        );
        check_pattern_range(
            self,
            "resume terminal replay",
            (const rex_u8 *)tail.data,
            tail.len,
            from_offset
        );
        exec_release_committed(self, session_id, terminal.final_offset);
    }
    rex_buf_free(&tail);
}

static void test_resume_preserves_output_drain(peer *self)
{
    rex_u32 first_stream = 0U;
    rex_u32 stream = 0U;
    char session_id[PEER_MAX_ID];
    char opened_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    rex_time started;
    rex_u64 elapsed;

    if (self->environment.os2)
        return;
    started = now_time(self);
    if (!open_exec(
            self,
            "(sleep 5; printf c89-resume-too-late) & printf c89-resume-early",
            &first_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, first_stream))
        return;
    if (!wait_output(self, first_stream, "c89-resume-early", PEER_EXEC_TIMEOUT_MS)) {
        CHECK_INT(self, "resume drain saw early output", 1, 0);
        return;
    }
    if (!resume_exec(self, session_id, 0U, &stream, opened_id, sizeof(opened_id)))
        return;
    CHECK_TEXT(self, "resume drain session id", session_id, opened_id);
    rex_buf_init(&output);
    if (read_exec_result(self, stream, &output, &terminal, error_code, sizeof(error_code))) {
        elapsed = elapsed_ms(started, now_time(self));
        CHECK_CONTAINS(self, "resume drain early", &output, "c89-resume-early");
        CHECK_EXCLUDES(self, "resume drain late", &output, "c89-resume-too-late");
        CHECK_INT(self, "resume drain waited", 1, elapsed >= 2500U);
        CHECK_INT(self, "resume drain finished", 1, elapsed < 4500U);
        exec_release_committed(self, session_id, terminal.final_offset);
    }
    rex_buf_free(&output);
}

static void test_exec_nonzero_exit(peer *self)
{
    rex_u32 stream_id = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    {
        char command[PEER_PATH_BYTES * 2U];
        int length =
            snprintf(command, sizeof(command), "%s --exit 7", self->environment.self_command);
        if (length <= 0 || (rex_size)length >= sizeof(command)) {
            FAIL(self, "the exit helper command is too long");
            return;
        }
        if (!open_exec(self, command, &stream_id, session_id, sizeof(session_id)))
            return;
    }
    if (!send_takeover(self, stream_id))
        return;
    rex_buf_init(&output);
    if (read_exec_result(self, stream_id, &output, &terminal, error_code, sizeof(error_code))) {
        CHECK_EXIT(self, "exit 7 result", &terminal, 7);
    }
    rex_buf_free(&output);
    exec_release(self, session_id);
}

static void test_non_pty_input_rejected(peer *self)
{
    rex_u32 exec_stream = 0U;
    rex_u32 input_stream = 0U;
    char session_id[PEER_MAX_ID];
    char code[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!open_input(self, session_id, 6U, &input_stream))
        goto cleanup;
    if (!send_raw_data(self, input_stream, "hello\n", 6U))
        goto cleanup;
    if (!peer_finish(self, input_stream))
        goto cleanup;
    if (read_error_code(self, input_stream, code, sizeof(code)))
        CHECK_TEXT(self, "non-PTY input error", "invalid_non_pty_input", code);

cleanup:
    exec_release(self, session_id);
}

static void test_interrupt(peer *self)
{
    rex_u32 exec_stream = 0U;
    rex_u32 input_stream = 0U;
    char session_id[PEER_MAX_ID];
    char response_id[PEER_MAX_ID];
    rex_message_kind kind = REX_MSG_ERROR;
    rex_buf body;
    rex_wire_ExecControlResponse response;
    rex_arena arena;

    response_id[0] = '\0';

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!open_input(self, session_id, 1U, &input_stream))
        goto cleanup;
    if (!send_raw_data(self, input_stream, "\x03", 1U))
        goto cleanup;
    if (!peer_finish(self, input_stream))
        goto cleanup;

    rex_buf_init(&body);
    if (!peer_read(self, input_stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        goto cleanup;
    }
    if (!CHECK_INT(self, "interrupt reply kind", REX_MSG_EXEC_WRITE_RESPONSE, kind)) {
        rex_buf_free(&body);
        goto cleanup;
    }
    rex_arena_init(&arena);
    memset(&response, 0, sizeof(response));
    if (rex_wire_ExecControlResponse_decode(
            view_of(body.data, body.len),
            &response,
            &arena,
            self->protocol_minor,
            NULL
        )
        != REX_OK) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "cannot decode interrupt response body=%lu",
            (unsigned long)body.len
        );
        dump_bytes("interrupt response body", body.data, body.len);
    } else if (!copy_text(response_id, sizeof(response_id), response.daemon_session_id)) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "interrupt session id length=%lu capacity=%lu",
            (unsigned long)response.daemon_session_id.len,
            (unsigned long)sizeof(response_id)
        );
    } else {
        CHECK_TEXT(self, "interrupt session id", session_id, response_id);
    }
    rex_arena_reset(&arena);
    rex_buf_free(&body);

    {
        rex_buf output;
        rex_wire_SourceTerminal terminal;
        char error_code[PEER_MAX_ID];

        rex_buf_init(&output);
        CHECK_INT(
            self,
            "interrupt terminal",
            1,
            read_exec_result(self, exec_stream, &output, &terminal, error_code, sizeof(error_code))
        );
        rex_buf_free(&output);
    }

cleanup:
    exec_release(self, session_id);
}

static void test_stop_and_release(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!exec_stop(self, session_id))
        return;
    {
        rex_buf output;
        rex_wire_SourceTerminal terminal;
        char error_code[PEER_MAX_ID];

        rex_buf_init(&output);
        CHECK_INT(
            self,
            "stop terminal",
            1,
            read_exec_result(self, exec_stream, &output, &terminal, error_code, sizeof(error_code))
        );
        rex_buf_free(&output);
    }
    exec_release(self, session_id);
}

static void test_release(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    exec_release(self, session_id);
}

static void test_takeover_timeout(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];
    char code[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    /* Deliberately skip ExecTakeover and wait for the stream deadline. */
    if (read_error_code(self, exec_stream, code, sizeof(code)))
        CHECK_TEXT(self, "takeover timeout error", "request_timeout", code);
}

static void test_input_timeout(peer *self)
{
    rex_u32 exec_stream = 0U;
    rex_u32 input_stream = 0U;
    char session_id[PEER_MAX_ID];
    char code[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!open_input(self, session_id, 6U, &input_stream))
        goto cleanup;
    if (!send_raw_data(self, input_stream, "ab", 2U))
        goto cleanup;
    /* Deliberately omit FIN so the input stream deadline expires. */
    if (read_error_code(self, input_stream, code, sizeof(code)))
        CHECK_TEXT(self, "input timeout error", "request_timeout", code);

cleanup:
    exec_release(self, session_id);
}

static int executable_directory(const char *argv0, char *directory, rex_size capacity)
{
    const char *separator = NULL;
    const char *cursor;
    rex_size length;

    directory[0] = '\0';
    if (argv0 == NULL)
        return 1;
    for (cursor = argv0; *cursor != '\0'; ++cursor) {
        if (*cursor == '\\' || *cursor == '/' || *cursor == ':')
            separator = cursor;
    }
    if (separator == NULL)
        return 1;
    length = (rex_size)(separator - argv0) + 1U;
    if (length >= capacity)
        return 0;
    memcpy(directory, argv0, length);
    directory[length] = '\0';
    return 1;
}

static const char *executable_name(const char *argv0)
{
    const char *name = argv0;

    if (argv0 == NULL)
        return "";
    for (; *argv0 != '\0'; ++argv0) {
        if (*argv0 == '\\' || *argv0 == '/' || *argv0 == ':')
            name = argv0 + 1;
    }
    return name;
}

static int local_command_name(const char *name, int os2, char *out, rex_size capacity)
{
    int length = snprintf(out, capacity, os2 ? "%s" : "./%s", name);

    return length > 0 && (rex_size)length < capacity;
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

static int prepare_directory(const char *path)
{
    peer_rmdir(path);
    return peer_mkdir(path) == 0;
}

static int write_config_shell(peer *self, const char *path)
{
#if defined(REX_PLATFORM_OS2)
    REX_UNUSED(self);
    REX_UNUSED(path);
    return 1;
#else
    FILE *file;
    int ok;

    REX_UNUSED(self);
    file = fopen(path, "w");
    if (file == NULL)
        return 0;
    ok = fprintf(
             file,
             "#!/bin/sh\n"
             "case \"$*\" in\n"
             "  *c89-shell-probe*) echo c89-peer-config-shell ;;\n"
             "esac\n"
             "exec /bin/sh \"$@\"\n"
         )
         > 0;
    if (fclose(file) != 0)
        ok = 0;
    if (ok && peer_chmod(path, 0755) != 0)
        ok = 0;
    return ok;
#endif
}

static int temp_directory(char *directory, rex_size capacity, char separator)
{
    const char *value = getenv("TMP");
    rex_size length;

    if (value == NULL || value[0] == '\0')
        value = getenv("TEMP");
    if (value == NULL || value[0] == '\0')
        value = getenv("TMPDIR");
    if (value == NULL || value[0] == '\0')
        value = (separator == '\\') ? "." : "/tmp";
    length = strlen(value);
    if (length + 2U > capacity)
        return 0;
    while (length > 1U && (value[length - 1U] == '/' || value[length - 1U] == '\\'))
        --length;
    memcpy(directory, value, length);
    directory[length] = '\0';
    return 1;
}

static int write_config(peer *self, const char *path, rex_u16 port)
{
    FILE *file = fopen(path, "w");

    if (file == NULL) {
        NOTE("cannot create the peer daemon config");
        return 0;
    }
    fprintf(file, "target = %s\n", PEER_TARGET);
    fprintf(file, "daemon_id = %s\n", PEER_DAEMON_ID);
    if (self->direct) {
        fprintf(file, "connection_mode = direct\n");
        fprintf(file, "listen_host = %s\n", self->listen_host);
        fprintf(file, "listen_port = %u\n", (unsigned)port);
    } else {
        fprintf(file, "connection_mode = reverse\n");
        fprintf(file, "reverse_broker_host = 127.0.0.1\n");
        fprintf(file, "reverse_broker_port = %u\n", (unsigned)port);
    }
    fprintf(file, "reverse_transport = http\n");
    fprintf(file, "reverse_allow_insecure_http = true\n");
    if (!self->direct)
        fprintf(file, "expected_broker_id = %s\n", PEER_BROKER_PRIMARY);
    fprintf(file, "allowed_brokers = %s, %s\n", PEER_BROKER_FOREIGN, PEER_BROKER_PRIMARY);
    fprintf(file, "default_shell = %s\n", self->config_shell);
    fprintf(file, "workdir = %s\n", self->config_workdir);
    fprintf(file, "max_open_sessions = 8\n");
    fprintf(file, "broker_disconnect_ttl_seconds = %u\n", (unsigned)PEER_TTL_SECONDS);
    fprintf(file, "request_timeout_ms = %u\n", PEER_REQUEST_TIMEOUT_MS);
    fprintf(file, "max_envelope_bytes = 1048576\n");
    fprintf(file, "log_level = info\n");
    if (fclose(file) != 0) {
        NOTE("cannot write the peer daemon config");
        return 0;
    }
    return 1;
}

static int start_daemon(peer *self, const char *workdir, const char *config)
{
    rex_spawn_req request;
    char command[PEER_PATH_BYTES * 2U];
    int length;

#if defined(REX_PLATFORM_OS2)
    /* Keep COMSPEC fallback from making default_shell selection unobservable. */
    length = snprintf(
        command,
        sizeof(command),
        "SET COMSPEC=C89NOEXE & %s \"%s\"",
        self->environment.daemon_command,
        config
    );
#else
    length =
        snprintf(command, sizeof(command), "%s \"%s\"", self->environment.daemon_command, config);
#endif
    if (length <= 0 || (rex_size)length >= sizeof(command)) {
        NOTE("the daemon command line is too long");
        return 0;
    }
    memset(&request, 0, sizeof(request));
    request.shell = self->environment.shell;
    request.command = command;
    request.workdir = (workdir != NULL && workdir[0] != '\0') ? workdir : NULL;
    request.spawn_timeout_ms = PEER_SPAWN_TIMEOUT_MS;
    {
        rex_error error;
        rex_result result;

        rex_error_clear(&error);
        result =
            rex_source_open(&self->daemon_source, self->loop, 1U, PEER_DAEMON_LOG_BYTES, &error);
        if (result == REX_OK) {
            request.source = self->daemon_source;
            result = rex_spawn(self->spawner, &self->blocks, &request, 1U, &self->daemon, &error);
        }
        if (result != REX_OK) {
            rex_source_release(self->daemon_source);
            self->daemon_source = NULL;
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "cannot start daemon: %s (code=%s)",
                error.message,
                rex_result_name(error.code)
            );
            fprintf(stderr, "  command: %s\n", command);
            fprintf(
                stderr,
                "  workdir: %s\n",
                request.workdir != NULL ? request.workdir : "(current)"
            );
            fprintf(stderr, "  shell: %s\n", request.shell);
            return 0;
        }
    }
    return 1;
}

static rex_result peer_connect(peer *self, rex_u32 timeout_ms, rex_error *err)
{
    rex_time deadline = after_ms(now_time(self), timeout_ms);
    rex_result result;

    self->net = NULL;
    result = rex_net_connect_begin(self->listen_host, self->listen_port, &self->net, err);
    if (result != REX_OK)
        return result;
    for (;;) {
        rex_bool ready = REX_FALSE;
        rex_u32 remaining;

        result = rex_net_connect_finish(self->net, &ready, err);
        if (result != REX_OK)
            break;
        if (ready)
            return REX_OK;
        remaining = wait_ms(now_time(self), deadline);
        if (remaining == 0U) {
            result = REX_ERR_TIMEOUT;
            break;
        }
        result = rex_net_wait_writable(self->net, remaining, err);
        if (result != REX_OK)
            break;
    }
    rex_net_close(self->net);
    self->net = NULL;
    return result;
}

static int connect_daemon(peer *self)
{
    rex_time deadline = after_ms(now_time(self), PEER_HANDSHAKE_TIMEOUT_MS);

    for (;;) {
        rex_error error;
        rex_result result;

        rex_error_clear(&error);
        result = peer_connect(self, 250U, &error);
        if (result == REX_OK)
            return 1;
        if (rex_time_reached(now_time(self), deadline)) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "daemon did not accept a direct connection: %s",
                error.message
            );
            return 0;
        }
        if (self->daemon_exited) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "daemon exited before accepting a direct connection"
            );
            return 0;
        }
    }
}

static int accept_daemon(peer *self)
{
    rex_time deadline = after_ms(now_time(self), PEER_HANDSHAKE_TIMEOUT_MS);

    for (;;) {
        rex_time now;
        rex_result result;

        drain_port(self);
        if (self->daemon_exited) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "daemon exited before connecting (elapsed=%lu ms)",
                (unsigned long)(elapsed_ms(
                    rex_time_sub(deadline, rex_duration_ms(PEER_HANDSHAKE_TIMEOUT_MS)),
                    now_time(self)
                ))
            );
            return 0;
        }
        result = rex_net_accept(self->listener, 100U, &self->net, NULL);
        if (result == REX_OK)
            return 1;
        if (result != REX_ERR_TIMEOUT) {
            failf_at(self, __FILE__, __LINE__, "accept failed: result=%s", rex_result_name(result));
            return 0;
        }
        now = now_time(self);
        if (rex_time_reached(now, deadline)) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "daemon did not connect within %lu ms",
                (unsigned long)PEER_HANDSHAKE_TIMEOUT_MS
            );
            return 0;
        }
    }
}

static int send_registration_ack(peer *self)
{
    rex_wire_ReverseRegistrationAck ack;
    rex_buf tlv;
    rex_buf out;
    rex_u8 length[4];
    rex_u8 major[2];
    int ok;

    memset(&ack, 0, sizeof(ack));
    ack.accepted = REX_TRUE;
    ack.message = str_of("accepted");
    rex_buf_init(&tlv);
    rex_buf_init(&out);
    ok = rex_wire_ReverseRegistrationAck_write(&tlv, &ack, 0U, NULL) == REX_OK
         && rex_buf_append(&out, REX_PROTOCOL_MAGIC, 8U, NULL) == REX_OK;
    if (!ok)
        FAIL(self, "cannot encode the registration ack");
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    major[1] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    if (ok)
        ok = rex_buf_append(&out, major, 2U, NULL) == REX_OK;
    rex_write_be32(length, (rex_u32)tlv.len);
    if (ok)
        ok = rex_buf_append(&out, length, 4U, NULL) == REX_OK;
    if (ok)
        ok = rex_buf_append(&out, tlv.data, tlv.len, NULL) == REX_OK;
    if (ok) {
        rex_result send_result = net_send_exact(self, out.data, out.len, PEER_HANDSHAKE_TIMEOUT_MS);
        if (send_result != REX_OK) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "cannot send registration ack len=%lu result=%s",
                (unsigned long)out.len,
                rex_result_name(send_result)
            );
            ok = 0;
        }
    }
    rex_buf_free(&tlv);
    rex_buf_free(&out);
    return ok;
}

static int receive_registration(peer *self)
{
    rex_u8 preface[10];
    rex_u8 length_bytes[4];
    rex_u8 *payload;
    rex_u32 length;
    rex_u16 major;
    rex_wire_ReverseRegistration registration;
    rex_arena arena;
    int ok = 0;

    if (!net_recv_exact(self, preface, sizeof(preface), PEER_HANDSHAKE_TIMEOUT_MS))
        goto done;
    if (memcmp(preface, REX_PROTOCOL_MAGIC, 8U) != 0) {
        failf_at(self, __FILE__, __LINE__, "invalid registration preface (magic mismatch)");
        dump_bytes("registration preface", preface, sizeof(preface));
        goto done;
    }
    major = (rex_u16)preface[8] | (rex_u16)((rex_u16)preface[9] << 8U);
    if (major != REX_PROTOCOL_MAJOR) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "unsupported registration major: expected %u actual %u",
            (unsigned)REX_PROTOCOL_MAJOR,
            (unsigned)major
        );
        goto done;
    }
    if (!net_recv_exact(self, length_bytes, sizeof(length_bytes), PEER_HANDSHAKE_TIMEOUT_MS))
        goto done;
    length = rex_read_be32(length_bytes);
    if (length == 0U || length > 65536U) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "invalid registration length=%lu",
            (unsigned long)length
        );
        dump_bytes("length bytes", length_bytes, sizeof(length_bytes));
        goto done;
    }
    payload = (rex_u8 *)malloc((rex_size)length);
    if (payload == NULL) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "cannot allocate registration payload length=%lu",
            (unsigned long)length
        );
        goto done;
    }
    if (!net_recv_exact(self, payload, (rex_size)length, PEER_HANDSHAKE_TIMEOUT_MS)) {
        free(payload);
        goto done;
    }
    rex_arena_init(&arena);
    memset(&registration, 0, sizeof(registration));
    if (rex_wire_ReverseRegistration_decode(
            view_of(payload, (rex_size)length),
            &registration,
            &arena,
            0U,
            NULL
        )
        != REX_OK) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "cannot decode registration length=%lu",
            (unsigned long)length
        );
        dump_bytes("registration payload", payload, (rex_size)length);
        rex_arena_reset(&arena);
        free(payload);
        goto done;
    }
    if (registration.target.len != strlen(PEER_TARGET)
        || memcmp(registration.target.data, PEER_TARGET, strlen(PEER_TARGET)) != 0) {
        char actual[PEER_MAX_ID];
        if (!copy_text(actual, sizeof(actual), registration.target))
            actual[0] = '\0';
        CHECK_TEXT(self, "registration target", PEER_TARGET, actual);
        rex_arena_reset(&arena);
        free(payload);
        goto done;
    }
    if (registration.daemon_instance_id.len == 16U) {
        memcpy(self->daemon_instance, registration.daemon_instance_id.data, 16U);
        self->daemon_instance[16] = '\0';
    }
    rex_arena_reset(&arena);
    free(payload);
    ok = 1;

done:
    return ok;
}

static int send_hello_with_broker_id(peer *self, rex_u32 control_id, const char *broker_id)
{
    rex_wire_Hello hello;
    rex_buf tlv;
    rex_buf body;
    rex_u8 major[2];
    int ok = 0;

    memset(&hello, 0, sizeof(hello));
    hello.min_minor = 0U;
    hello.max_minor = REX_PROTOCOL_MAX_MINOR;
    hello.broker_id = str_of(broker_id);
    rex_buf_init(&tlv);
    rex_buf_init(&body);
    if (rex_wire_Hello_write(&tlv, &hello, 0U, NULL) != REX_OK
        || rex_buf_append(&body, REX_PROTOCOL_MAGIC, 8U, NULL) != REX_OK)
        goto done;
    major[0] = (rex_u8)(REX_PROTOCOL_MAJOR & 0xFFU);
    major[1] = (rex_u8)(REX_PROTOCOL_MAJOR >> 8U);
    if (rex_buf_append(&body, major, 2U, NULL) != REX_OK
        || rex_buf_append(&body, tlv.data, tlv.len, NULL) != REX_OK)
        goto done;
    ok = peer_send(self, control_id, REX_MSG_HELLO, &body);

done:
    rex_buf_free(&tlv);
    rex_buf_free(&body);
    return ok;
}

static int reject_empty_broker_id(peer *self)
{
    rex_u32 control_id = 0U;
    rex_time deadline;

    if (!peer_open_stream(self, &control_id) || !send_hello_with_broker_id(self, control_id, ""))
        return 0;
    deadline = after_ms(now_time(self), PEER_HANDSHAKE_TIMEOUT_MS);
    while (rex_time_before(now_time(self), deadline)) {
        peer_stream *stream = stream_slot(self, control_id, 1);
        rex_message_kind kind;
        rex_view body;
        rex_size consumed = 0U;
        rex_envelope_status status;
        int pumped;

        if (stream == NULL) {
            FAIL(self, "empty-identity control stream disappeared before rejection");
            return 0;
        }
        if (stream->input.len != 0U) {
            status = rex_envelope_decode_limited(
                view_of(stream->input.data, stream->input.len),
                0U,
                &kind,
                &body,
                &consumed,
                NULL
            );
            if (status == REX_ENVELOPE_OK && kind == REX_MSG_ERROR)
                return 1;
            FAIL(self, "daemon accepted or mishandled an empty broker identity");
            return 0;
        }
        if (stream->closed || stream->reset)
            return 1;
        pumped = peer_pump(self, 50U);
        if (pumped < 0)
            return 1;
    }
    FAIL(self, "daemon did not reject an empty broker identity");
    return 0;
}

static int handshake_control_as(
    peer *self,
    rex_u32 *control_id,
    const char *broker_id,
    char *connection_id,
    rex_size connection_capacity
)
{
    rex_wire_Welcome welcome;
    rex_wire_Activate activate;
    rex_wire_Activated activated;
    rex_buf body;
    rex_message_kind kind = REX_MSG_ERROR;
    rex_arena arena;
    int ok = 0;

    *control_id = 0U;
    connection_id[0] = '\0';
    rex_buf_init(&body);
    if (!peer_open_stream(self, control_id))
        goto done;
    if (!send_hello_with_broker_id(self, *control_id, broker_id))
        goto done;

    rex_buf_clear(&body);
    if (!peer_read(self, *control_id, &kind, &body, PEER_HANDSHAKE_TIMEOUT_MS))
        goto done;
    if (kind != REX_MSG_WELCOME) {
        if (kind == REX_MSG_ERROR) {
            dump_wire_error(self, __FILE__, __LINE__, "handshake", view_of(body.data, body.len));
        } else {
            CHECK_INT(self, "handshake reply kind", REX_MSG_WELCOME, kind);
        }
        goto done;
    }
    if (body.len < 10U || memcmp(body.data, REX_PROTOCOL_MAGIC, 8U) != 0) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "invalid Welcome preface body=%lu magic=%d",
            (unsigned long)body.len,
            body.len >= 8U ? memcmp(body.data, REX_PROTOCOL_MAGIC, 8U) : -1
        );
        dump_bytes("Welcome body", body.data, body.len);
        goto done;
    }
    rex_arena_init(&arena);
    memset(&welcome, 0, sizeof(welcome));
    if (rex_wire_Welcome_decode(
            view_of(body.data + 10U, body.len - 10U),
            &welcome,
            &arena,
            0U,
            NULL
        )
        != REX_OK) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "cannot decode Welcome body=%lu",
            (unsigned long)body.len
        );
        dump_bytes("Welcome TLV", body.data + 10U, body.len - 10U);
        rex_arena_reset(&arena);
        goto done;
    }
    if (!CHECK_INT(
            self,
            "negotiated protocol minor",
            REX_PROTOCOL_MAX_MINOR,
            welcome.protocol_minor
        )) {
        rex_arena_reset(&arena);
        goto done;
    }
    self->protocol_minor = welcome.protocol_minor;
    CHECK_INT(
        self,
        "welcome file tools capability",
        1,
        welcome.metadata.capabilities.supports_file_tools
    );
    {
        rex_buf version;

        rex_buf_init(&version);
        if (rex_buf_append(
                &version,
                welcome.metadata.identity.daemon_version.data,
                welcome.metadata.identity.daemon_version.len,
                NULL
            )
            == REX_OK)
            CHECK_CONTAINS(self, "welcome daemon version", &version, "+c89.");
        rex_buf_free(&version);
    }
    if (!copy_text(connection_id, connection_capacity, welcome.connection_id)) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "Welcome connection id length=%lu capacity=%lu",
            (unsigned long)welcome.connection_id.len,
            (unsigned long)connection_capacity
        );
        rex_arena_reset(&arena);
        goto done;
    }
    rex_arena_reset(&arena);

    memset(&activate, 0, sizeof(activate));
    activate.connection_id = str_of(connection_id);
    rex_buf_clear(&body);
    if (rex_wire_Activate_write(&body, &activate, self->protocol_minor, NULL) != REX_OK) {
        FAIL(self, "cannot encode Activate");
        goto done;
    }
    if (!peer_send(self, *control_id, REX_MSG_ACTIVATE, &body))
        goto done;

    rex_buf_clear(&body);
    if (!peer_read(self, *control_id, &kind, &body, PEER_HANDSHAKE_TIMEOUT_MS))
        goto done;
    if (kind != REX_MSG_ACTIVATED) {
        if (kind == REX_MSG_ERROR) {
            dump_wire_error(self, __FILE__, __LINE__, "activate", view_of(body.data, body.len));
        } else {
            CHECK_INT(self, "activate reply kind", REX_MSG_ACTIVATED, kind);
        }
        goto done;
    }
    rex_arena_init(&arena);
    memset(&activated, 0, sizeof(activated));
    if (rex_wire_Activated_decode(
            view_of(body.data, body.len),
            &activated,
            &arena,
            self->protocol_minor,
            NULL
        )
        != REX_OK) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "cannot decode Activated body=%lu",
            (unsigned long)body.len
        );
        dump_bytes("Activated body", body.data, body.len);
        rex_arena_reset(&arena);
        goto done;
    }
    if (activated.connection_id.len != strlen(connection_id)
        || memcmp(activated.connection_id.data, connection_id, strlen(connection_id)) != 0) {
        char actual[PEER_MAX_ID];
        if (!copy_text(actual, sizeof(actual), activated.connection_id))
            actual[0] = '\0';
        CHECK_TEXT(self, "activated connection id", connection_id, actual);
        rex_arena_reset(&arena);
        goto done;
    }
    rex_arena_reset(&arena);
    ok = 1;

done:
    rex_buf_free(&body);
    return ok;
}

static int handshake_control(
    peer *self,
    rex_u32 *control_id,
    char *connection_id,
    rex_size connection_capacity
)
{
    return handshake_control_as(
        self,
        control_id,
        PEER_BROKER_PRIMARY,
        connection_id,
        connection_capacity
    );
}

static void reset_peer_streams(peer *self)
{
    unsigned index;

    for (index = 0U; index < PEER_MAX_STREAMS; ++index)
        rex_buf_free(&self->streams[index].input);
    memset(self->streams, 0, sizeof(self->streams));
    for (index = 0U; index < PEER_MAX_STREAMS; ++index)
        rex_buf_init(&self->streams[index].input);
}

static int reconnect_daemon(peer *self, char *connection_id, rex_size connection_capacity)
{
    rex_u32 control_id = 0U;

    if (self->mux != NULL) {
        rex_yamux_destroy(self->mux);
        self->mux = NULL;
    }
    if (self->net != NULL) {
        rex_net_close(self->net);
        self->net = NULL;
    }
    reset_peer_streams(self);
    if (self->direct) {
        if (!connect_daemon(self))
            return 0;
    } else {
        if (!accept_daemon(self))
            return 0;
        if (!receive_registration(self))
            return 0;
        if (!send_registration_ack(self))
            return 0;
    }
    self->mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    if (self->mux == NULL) {
        NOTE("cannot create the reconnect yamux client");
        return 0;
    }
    if (!handshake_control(self, &control_id, connection_id, connection_capacity))
        return 0;
    snprintf(self->connection_id, sizeof(self->connection_id), "%s", connection_id);
    return 1;
}

static void reset_case_state(peer *self)
{
    reset_peer_streams(self);
    rex_buf_clear(&self->tx);
}

static void close_peer(peer *self, const char *config_path)
{
    unsigned index;

    if (self->mux != NULL)
        rex_yamux_destroy(self->mux);
    self->mux = NULL;
    if (self->net != NULL)
        rex_net_close(self->net);
    self->net = NULL;
    if (self->listener != NULL)
        rex_net_close(self->listener);
    self->listener = NULL;
    if (self->daemon != NULL) {
        rex_proc_kill(self->daemon);
        rex_proc_release(self->daemon);
        self->daemon = NULL;
    }
    drain_port(self);
    rex_source_release(self->daemon_source);
    self->daemon_source = NULL;
    if (self->spawner != NULL) {
        rex_spawner_close(self->spawner);
        self->spawner = NULL;
    }
    if (self->loop != NULL) {
        rex_loop_close(self->loop);
        self->loop = NULL;
    }
    rex_block_pool_free(&self->blocks);
    if (config_path != NULL && config_path[0] != '\0')
        remove(config_path);
    if (!self->environment.os2 && self->config_shell[0] != '\0')
        remove(self->config_shell);
    if (self->config_workdir[0] != '\0')
        peer_rmdir(self->config_workdir);
    if (self->request_workdir[0] != '\0')
        peer_rmdir(self->request_workdir);
    for (index = 0U; index < PEER_MAX_STREAMS; ++index)
        rex_buf_free(&self->streams[index].input);
    rex_buf_free(&self->daemon_log);
    rex_buf_free(&self->tx);
}

typedef struct {
    const char *name;
    void (*run)(peer *self);
} peer_case;

typedef enum {
    PEER_CASE_PASSED,
    PEER_CASE_FAILED,
    PEER_CASE_SKIPPED,
    PEER_CASE_SETUP_FAILED
} peer_case_result;

static void test_session_limit(peer *self)
{
    rex_u32 streams[PEER_SESSION_LIMIT];
    char ids[PEER_SESSION_LIMIT][PEER_MAX_ID];
    unsigned opened = 0U;
    unsigned index;

    for (index = 0U; index < PEER_SESSION_LIMIT; ++index) {
        if (!open_exec(
                self,
                self->environment.long_command,
                &streams[index],
                ids[index],
                sizeof(ids[index])
            ))
            return;
        if (!send_takeover(self, streams[index]))
            return;
        ++opened;
    }
    CHECK_INT(self, "open sessions", PEER_SESSION_LIMIT, opened);
    open_exec_expect_error(
        self,
        self->environment.long_command,
        NULL,
        NULL,
        REX_FALSE,
        "exec_session_limit_exceeded"
    );
    for (index = 0U; index < opened; ++index)
        (void)exec_release(self, ids[index]);
}

static void test_peer_close(peer *self)
{
    char command[PEER_PATH_BYTES * 2U];
    char connection_id[PEER_MAX_ID];
    char old_instance[17];
    rex_u32 first_stream = 0U;
    rex_u32 stream = 0U;
    char session_id[PEER_MAX_ID];
    char opened_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (self->daemon_exited) {
        CHECK_INT(self, "daemon exit before reconnect", 0, self->daemon_exit_code);
        return;
    }
    if (self->net == NULL) {
        FAIL(self, "peer close needs an open connection");
        return;
    }
    snprintf(
        command,
        sizeof(command),
        "%s --bytes %u",
        self->environment.self_command,
        (unsigned)PEER_RESUME_BYTES
    );
    if (!open_exec(self, command, &first_stream, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, first_stream))
        return;
    memcpy(old_instance, self->daemon_instance, sizeof(old_instance));
    rex_net_close(self->net);
    self->net = NULL;
    if (!reconnect_daemon(self, connection_id, sizeof(connection_id)))
        return;
    CHECK_INT(
        self,
        "daemon instance survives reconnect",
        1,
        memcmp(old_instance, self->daemon_instance, sizeof(old_instance)) == 0
    );
    if (!resume_exec(self, session_id, 0U, &stream, opened_id, sizeof(opened_id)))
        return;
    CHECK_TEXT(self, "reconnect resume session id", session_id, opened_id);
    rex_buf_init(&output);
    if (read_exec_result(self, stream, &output, &terminal, error_code, sizeof(error_code))) {
        CHECK_INT(self, "reconnect output length", (long)PEER_RESUME_BYTES, (long)output.len);
        check_pattern_range(self, "reconnect replay", (const rex_u8 *)output.data, output.len, 0U);
        exec_release_committed(self, session_id, terminal.final_offset);
    }
    rex_buf_free(&output);
}

static void init_connection_peer(peer *target, peer *source)
{
    unsigned index;

    memset(target, 0, sizeof(*target));
    target->loop = source->loop;
    target->spawner = source->spawner;
    target->daemon_owner = source->daemon_owner != NULL ? source->daemon_owner : source;
    target->blocks = source->blocks;
    target->environment = source->environment;
    target->direct = source->direct;
    target->case_name = source->case_name;
    snprintf(target->listen_host, sizeof(target->listen_host), "%s", source->listen_host);
    target->listen_port = source->listen_port;
    rex_buf_init(&target->daemon_log);
    rex_buf_init(&target->tx);
    for (index = 0U; index < PEER_MAX_STREAMS; ++index)
        rex_buf_init(&target->streams[index].input);
}

static void release_connection_peer(peer *target)
{
    unsigned index;

    if (target->mux != NULL)
        rex_yamux_destroy(target->mux);
    target->mux = NULL;
    if (target->net != NULL)
        rex_net_close(target->net);
    target->net = NULL;
    for (index = 0U; index < PEER_MAX_STREAMS; ++index)
        rex_buf_free(&target->streams[index].input);
    rex_buf_free(&target->daemon_log);
    rex_buf_free(&target->tx);
}

static void test_direct_retention(peer *self)
{
    char connection_id[PEER_MAX_ID];
    rex_u32 stream = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (!self->direct) {
        case_skip(self, "direct mode only");
        return;
    }
    if (!open_exec(self, "echo c89-retention", &stream, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, stream))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, stream, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    CHECK_CONTAINS(self, "retention source output", &output, "c89-retention");
    CHECK_EXIT(self, "retention source exit", &terminal, 0);
    rex_buf_free(&output);

    rex_net_close(self->net);
    self->net = NULL;
    /* Retention expiry is a real daemon timer; wait past TTL with a margin. */
    peer_sleep(self, (PEER_TTL_SECONDS + 1U) * 1000U);
    if (!reconnect_daemon(self, connection_id, sizeof(connection_id)))
        return;
    resume_exec_expect_error(self, session_id, "unknown_session");
}

static void test_direct_rotation(peer *self)
{
    /* These connections are sequential. Keep the reused record off the
       OS/2 main stack; the test driver is single-threaded. */
    static peer connection;
    char connection_id[PEER_MAX_ID];
    char foreign_connection_id[PEER_MAX_ID];
    char command[PEER_PATH_BYTES * 2U];
    rex_u32 first_stream = 0U;
    rex_u32 stream = 0U;
    rex_u32 control_id = 0U;
    char session_id[PEER_MAX_ID];
    char opened_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (!self->direct) {
        case_skip(self, "direct mode only");
        return;
    }
    snprintf(
        command,
        sizeof(command),
        "%s --bytes %u",
        self->environment.self_command,
        (unsigned)PEER_RESUME_BYTES
    );
    if (!open_exec(self, command, &first_stream, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, first_stream))
        return;

    init_connection_peer(&connection, self);
    if (!connect_daemon(&connection))
        goto done_empty_identity;
    connection.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    if (connection.mux == NULL) {
        NOTE("cannot create empty-identity yamux client");
        goto done_empty_identity;
    }
    CHECK_INT(self, "empty broker identity rejected", 1, reject_empty_broker_id(&connection));
done_empty_identity:
    release_connection_peer(&connection);

    init_connection_peer(&connection, self);
    if (!connect_daemon(&connection))
        goto done_foreign_owner;
    connection.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    if (connection.mux == NULL) {
        NOTE("cannot create foreign-owner yamux client");
        goto done_foreign_owner;
    }
    if (!handshake_control_as(
            &connection,
            &control_id,
            PEER_BROKER_FOREIGN,
            foreign_connection_id,
            sizeof(foreign_connection_id)
        ))
        goto done_foreign_owner;
    CHECK_INT(
        self,
        "foreign broker release rejected",
        1,
        exec_release_abandon_error(&connection, session_id, "unauthorized")
    );
done_foreign_owner:
    release_connection_peer(&connection);

    init_connection_peer(&connection, self);
    if (!connect_daemon(&connection))
        goto done;
    connection.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    if (connection.mux == NULL) {
        NOTE("cannot create the rotation yamux client");
        goto done;
    }
    if (!handshake_control(&connection, &control_id, connection_id, sizeof(connection_id)))
        goto done;
    CHECK_INT(
        self,
        "rotation uses a new connection",
        1,
        strcmp(connection_id, self->connection_id) != 0
    );
    if (!resume_exec(&connection, session_id, 0U, &stream, opened_id, sizeof(opened_id)))
        goto done;
    CHECK_TEXT(self, "rotation resume session id", session_id, opened_id);
    rex_buf_init(&output);
    if (read_exec_result(&connection, stream, &output, &terminal, error_code, sizeof(error_code))) {
        CHECK_INT(self, "rotation output length", (long)PEER_RESUME_BYTES, (long)output.len);
        check_pattern_range(self, "rotation replay", (const rex_u8 *)output.data, output.len, 0U);
        exec_release_committed(&connection, session_id, terminal.final_offset);
    }
    rex_buf_free(&output);
    snprintf(self->connection_id, sizeof(self->connection_id), "%s", connection_id);

done:
    release_connection_peer(&connection);
}

static void test_direct_output_disconnect(peer *self)
{
    rex_u32 stream = 0U;
    rex_u32 recovered_stream = 0U;
    char connection_id[PEER_MAX_ID];
    char session_id[PEER_MAX_ID];
    char recovered_id[PEER_MAX_ID];
    char error_code[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;

    if (!self->direct || self->environment.os2) {
        case_skip(self, !self->direct ? "direct mode only" : "requires POSIX yes command");
        return;
    }
    if (!open_exec(self, "yes direct-sigpipe", &stream, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, stream))
        return;
    if (!wait_output(self, stream, "direct-sigpipe", PEER_EXEC_TIMEOUT_MS)) {
        CHECK_INT(self, "direct disconnect saw output", 1, 0);
        return;
    }
    if (self->mux != NULL) {
        rex_yamux_destroy(self->mux);
        self->mux = NULL;
    }
    if (self->net != NULL) {
        rex_net_close(self->net);
        self->net = NULL;
    }
    reset_peer_streams(self);
    if (!reconnect_daemon(self, connection_id, sizeof(connection_id)))
        return;
    (void)exec_release(self, session_id);
    if (!open_exec(
            self,
            "printf direct-sigpipe-recovered",
            &recovered_stream,
            recovered_id,
            sizeof(recovered_id)
        ))
        return;
    if (!send_takeover(self, recovered_stream))
        return;
    rex_buf_init(&output);
    if (read_exec_result(
            self,
            recovered_stream,
            &output,
            &terminal,
            error_code,
            sizeof(error_code)
        )) {
        CHECK_INT(
            self,
            "direct sigpipe output length",
            (long)strlen("direct-sigpipe-recovered"),
            (long)output.len
        );
        CHECK_INT(
            self,
            "direct sigpipe output",
            1,
            output.len == strlen("direct-sigpipe-recovered")
                && memcmp(output.data, "direct-sigpipe-recovered", output.len) == 0
        );
        CHECK_EXIT(self, "direct sigpipe exit", &terminal, 0);
    }
    rex_buf_free(&output);
}

/* File RPCs use the same stream/envelope helpers as exec and transfer. */
static int peer_file_reply(peer *self, rex_u32 stream, rex_message_kind expected, rex_buf *body)
{
    rex_message_kind kind = REX_MSG_ERROR;

    if (!peer_read(self, stream, &kind, body, PEER_EXEC_TIMEOUT_MS))
        return 0;
    if (kind == expected)
        return 1;
    if (kind == REX_MSG_ERROR)
        dump_wire_error(self, __FILE__, __LINE__, "file tools", view_of(body->data, body->len));
    else
        CHECK_INT(self, "file reply kind", expected, kind);
    return 0;
}

static int
peer_file_write(peer *self, const char *path, rex_view content, rex_bool created, rex_u64 lines)
{
    rex_wire_FileWriteStart request;
    rex_wire_FileWriteResponse response;
    rex_u32 stream = 0U;
    rex_buf body;
    rex_arena arena;
    rex_size offset = 0U;
    int ok = 0;

    memset(&request, 0, sizeof(request));
    request.path = str_of(path);
    request.content_bytes = content.len;
    rex_buf_init(&body);
    rex_arena_init(&arena);
    if (!peer_open_stream(self, &stream))
        goto done;
    if (!CHECK_INT(
            self,
            "encode file write",
            REX_OK,
            rex_wire_FileWriteStart_write(&body, &request, self->protocol_minor, NULL)
        )
        || !peer_send(self, stream, REX_MSG_FILE_WRITE_START, &body))
        goto done;
    while (offset < content.len) {
        rex_buf chunk;

        /* The first block ends inside the euro sign in the large fixture.
           Later blocks force receive-credit replenishment past one window. */
        rex_buf_init(&chunk);
        chunk.data = (rex_u8 *)content.data + offset;
        chunk.len = REX_MIN(content.len - offset, offset == 0U ? 6U : 8192U);
        if (!peer_send(self, stream, REX_MSG_RAW_DATA, &chunk))
            goto done;
        offset += chunk.len;
    }
    if (!peer_finish(self, stream)
        || !peer_file_reply(self, stream, REX_MSG_FILE_WRITE_RESPONSE, &body))
        goto done;
    memset(&response, 0, sizeof(response));
    if (!CHECK_INT(
            self,
            "decode file write",
            REX_OK,
            rex_wire_FileWriteResponse_decode(
                view_of(body.data, body.len),
                &response,
                &arena,
                self->protocol_minor,
                NULL
            )
        ))
        goto done;
    ok = CHECK_INT(self, "file write created", created, response.created)
         && CHECK_INT(self, "file write line count", lines, response.line_count)
         && read_stream_close(self, stream, PEER_EXEC_TIMEOUT_MS);

done:
    rex_arena_reset(&arena);
    rex_buf_free(&body);
    return ok;
}

static int peer_file_read(
    peer *self,
    const char *path,
    rex_u64 offset,
    rex_u64 limit,
    const char *expected,
    rex_u64 lines,
    rex_bool eof,
    rex_u64 total
)
{
    rex_wire_FileReadRequest request;
    rex_wire_FileReadComplete complete;
    rex_u32 stream = 0U;
    rex_buf body;
    rex_buf output;
    rex_arena arena;
    int ok = 0;

    memset(&request, 0, sizeof(request));
    request.path = str_of(path);
    request.has_offset = REX_TRUE;
    request.offset = offset;
    request.limit = limit;
    rex_buf_init(&body);
    rex_buf_init(&output);
    rex_arena_init(&arena);
    if (!peer_open_stream(self, &stream))
        goto done;
    if (!CHECK_INT(
            self,
            "encode file read",
            REX_OK,
            rex_wire_FileReadRequest_write(&body, &request, self->protocol_minor, NULL)
        )
        || !peer_send(self, stream, REX_MSG_FILE_READ_REQUEST, &body) || !peer_finish(self, stream))
        goto done;
    for (;;) {
        rex_message_kind kind = REX_MSG_ERROR;

        if (!peer_read(self, stream, &kind, &body, PEER_EXEC_TIMEOUT_MS))
            goto done;
        if (kind == REX_MSG_RAW_DATA) {
            if (!CHECK_INT(
                    self,
                    "file read stays within expected text",
                    1,
                    body.len <= strlen(expected) - output.len
                ))
                goto done;
            if (!CHECK_INT(
                    self,
                    "collect file text",
                    REX_OK,
                    rex_buf_append(&output, body.data, body.len, NULL)
                ))
                goto done;
        } else if (kind == REX_MSG_FILE_READ_COMPLETE) {
            break;
        } else {
            if (kind == REX_MSG_ERROR)
                dump_wire_error(
                    self,
                    __FILE__,
                    __LINE__,
                    "file read",
                    view_of(body.data, body.len)
                );
            else
                CHECK_INT(self, "file read reply kind", REX_MSG_FILE_READ_COMPLETE, kind);
            goto done;
        }
    }
    memset(&complete, 0, sizeof(complete));
    if (!CHECK_INT(
            self,
            "decode file read complete",
            REX_OK,
            rex_wire_FileReadComplete_decode(
                view_of(body.data, body.len),
                &complete,
                &arena,
                self->protocol_minor,
                NULL
            )
        ))
        goto done;
    ok = CHECK_INT(self, "file read text length", strlen(expected), output.len)
         && CHECK_INT(self, "file read text", 0, memcmp(output.data, expected, output.len))
         && CHECK_INT(self, "file read lines", lines, complete.lines_returned)
         && CHECK_INT(self, "file read eof", eof, complete.eof)
         && CHECK_INT(self, "file read total presence", eof, complete.has_total_lines);
    if (ok && eof)
        ok = CHECK_INT(self, "file read total", total, complete.total_lines);
    if (ok)
        ok = read_stream_close(self, stream, PEER_EXEC_TIMEOUT_MS);

done:
    rex_arena_reset(&arena);
    rex_buf_free(&output);
    rex_buf_free(&body);
    return ok;
}

static int peer_file_edit(
    peer *self,
    const char *path,
    const char *old_text,
    const char *new_text,
    const char *expected_error
)
{
    rex_wire_FileEditRequest request;
    rex_wire_FileEditResponse response;
    rex_u32 stream = 0U;
    rex_buf body;
    rex_arena arena;
    int ok = 0;

    memset(&request, 0, sizeof(request));
    request.path = str_of(path);
    request.old_string = str_of(old_text);
    request.new_string = str_of(new_text);
    rex_buf_init(&body);
    rex_arena_init(&arena);
    if (!peer_open_stream(self, &stream))
        goto done;
    if (!CHECK_INT(
            self,
            "encode file edit",
            REX_OK,
            rex_wire_FileEditRequest_write(&body, &request, self->protocol_minor, NULL)
        )
        || !peer_send(self, stream, REX_MSG_FILE_EDIT_REQUEST, &body) || !peer_finish(self, stream))
        goto done;
    if (expected_error != NULL) {
        char code[PEER_MAX_ID];

        ok = read_error_code(self, stream, code, sizeof(code))
             && CHECK_TEXT(self, "file edit rejection", expected_error, code);
    } else if (peer_file_reply(self, stream, REX_MSG_FILE_EDIT_RESPONSE, &body)) {
        memset(&response, 0, sizeof(response));
        ok = CHECK_INT(
                 self,
                 "decode file edit",
                 REX_OK,
                 rex_wire_FileEditResponse_decode(
                     view_of(body.data, body.len),
                     &response,
                     &arena,
                     self->protocol_minor,
                     NULL
                 )
             )
             && CHECK_INT(self, "file edit replacements", 1, response.replacements)
             && CHECK_INT(self, "file edit line count", 2, response.line_count);
    }
    if (ok)
        ok = read_stream_close(self, stream, PEER_EXEC_TIMEOUT_MS);

done:
    rex_arena_reset(&arena);
    rex_buf_free(&body);
    return ok;
}

static int peer_patch_encoded(
    peer *self,
    const char *patch_text,
    const char *encoding,
    const char *expected_output,
    const char *expected_error
)
{
    rex_wire_PatchApplyRequest request;
    rex_wire_PatchApplyResponse response;
    rex_u32 stream = 0U;
    rex_buf body;
    rex_arena arena;
    int ok = 0;

    memset(&request, 0, sizeof(request));
    request.patch = str_of(patch_text);
    if (encoding != NULL) {
        request.has_encoding = REX_TRUE;
        request.encoding = str_of(encoding);
    }
    rex_buf_init(&body);
    rex_arena_init(&arena);
    if (!peer_open_stream(self, &stream))
        goto done;
    if (!CHECK_INT(
            self,
            "encode patch apply",
            REX_OK,
            rex_wire_PatchApplyRequest_write(&body, &request, self->protocol_minor, NULL)
        )
        || !peer_send(self, stream, REX_MSG_PATCH_APPLY_REQUEST, &body)
        || !peer_finish(self, stream))
        goto done;
    if (expected_error != NULL) {
        char code[PEER_MAX_ID];

        ok = read_error_code(self, stream, code, sizeof(code))
             && CHECK_TEXT(self, "patch rejection", expected_error, code);
    } else if (peer_file_reply(self, stream, REX_MSG_PATCH_APPLY_RESPONSE, &body)) {
        rex_buf text;

        memset(&response, 0, sizeof(response));
        text.base = text.data = (rex_u8 *)response.output.data;
        text.len = text.cap = response.output.len;
        ok = CHECK_INT(
                 self,
                 "decode patch apply",
                 REX_OK,
                 rex_wire_PatchApplyResponse_decode(
                     view_of(body.data, body.len),
                     &response,
                     &arena,
                     self->protocol_minor,
                     NULL
                 )
             )
             && CHECK_INT(self, "patch output present", 1, response.output.len != 0U);
        if (ok) {
            text.base = text.data = (rex_u8 *)response.output.data;
            text.len = text.cap = response.output.len;
            ok = CHECK_CONTAINS(self, "patch output", &text, expected_output);
        }
    }
    if (ok)
        ok = read_stream_close(self, stream, PEER_EXEC_TIMEOUT_MS);

done:
    rex_arena_reset(&arena);
    rex_buf_free(&body);
    return ok;
}

static int peer_patch(
    peer *self,
    const char *patch_text,
    const char *expected_output,
    const char *expected_error
)
{
    return peer_patch_encoded(self, patch_text, NULL, expected_output, expected_error);
}

static void test_patch(peer *self)
{
    char path[PEER_PATH_BYTES];
    char patch[PEER_PATH_BYTES * 3U];
    FILE *file;

    if (!case_path(
            self,
            self->request_workdir,
            "PATCH.TXT",
            self->environment.os2 ? '\\' : '/',
            path,
            sizeof(path)
        ))
        return;
    remove(path);
    snprintf(
        patch,
        sizeof(patch),
        "*** Begin Patch\n*** Add File: %s\n+one\n+two\n*** End Patch\n",
        path
    );
    if (!peer_patch(self, patch, "A ", NULL))
        goto done;
    (void)peer_file_read(
        self,
        path,
        0U,
        10U,
        "1: one\n2: two\n\n(EOF reached, file has 2 lines)",
        2U,
        REX_TRUE,
        2U
    );
    snprintf(
        patch,
        sizeof(patch),
        "*** Begin Patch\n*** Update File: %s\n@@\n-one\n+ONE\n*** End Patch\n",
        path
    );
    if (!peer_patch(self, patch, "M ", NULL))
        goto done;
    (void)peer_file_read(
        self,
        path,
        0U,
        10U,
        "1: ONE\n2: two\n\n(EOF reached, file has 2 lines)",
        2U,
        REX_TRUE,
        2U
    );
    {
        char moved[PEER_PATH_BYTES];

        if (!case_path(
                self,
                self->request_workdir,
                "PATCH-MOVED.TXT",
                self->environment.os2 ? '\\' : '/',
                moved,
                sizeof(moved)
            ))
            goto done;
        remove(moved);
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Update File: %s\n*** Move to: %s\n@@\n-ONE\n+ONE\n*** End "
            "Patch\n",
            path,
            moved
        );
        if (!peer_patch(self, patch, "M ", NULL))
            goto done;
        (void)peer_file_read(
            self,
            moved,
            0U,
            10U,
            "1: ONE\n2: two\n\n(EOF reached, file has 2 lines)",
            2U,
            REX_TRUE,
            2U
        );
        file = fopen(path, "rb");
        CHECK_INT(self, "patch move removed source", 1, file == NULL);
        if (file != NULL)
            fclose(file);
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Delete File: %s\n*** End Patch\n",
            moved
        );
        if (!peer_patch(self, patch, "D ", NULL))
            goto done;
        remove(moved);
    }
    {
        char context_path[PEER_PATH_BYTES];

        if (!case_path(
                self,
                self->request_workdir,
                "PATCH-CTX.TXT",
                self->environment.os2 ? '\\' : '/',
                context_path,
                sizeof(context_path)
            ))
            goto done;
        remove(context_path);
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Add File: %s\n+alpha\n+beta\n+gamma\n*** End Patch\n",
            context_path
        );
        if (!peer_patch(self, patch, "A ", NULL))
            goto done;
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Update File: %s\n@@ beta\n beta\n-gamma\n+delta\n*** End Patch\n",
            context_path
        );
        if (!peer_patch(self, patch, "M ", NULL))
            goto done;
        (void)peer_file_read(
            self,
            context_path,
            0U,
            10U,
            "1: alpha\n2: beta\n3: delta\n\n(EOF reached, file has 3 lines)",
            3U,
            REX_TRUE,
            3U
        );
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Delete File: %s\n*** End Patch\n",
            context_path
        );
        if (!peer_patch(self, patch, "D ", NULL))
            goto done;
        remove(context_path);
    }
    {
        char crlf_path[PEER_PATH_BYTES];
        static const char crlf_before[] = "one\r\ntwo\r\n";
        static const char crlf_after[] = "ONE\r\ntwo\r\n";

        if (!case_path(
                self,
                self->request_workdir,
                "PATCH-CRLF.TXT",
                self->environment.os2 ? '\\' : '/',
                crlf_path,
                sizeof(crlf_path)
            ))
            goto done;
        remove(crlf_path);
        if (!peer_file_write(
                self,
                crlf_path,
                view_of(crlf_before, sizeof(crlf_before) - 1U),
                REX_TRUE,
                2U
            ))
            goto done;
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Update File: %s\n@@\n-one\n+ONE\n*** End Patch\n",
            crlf_path
        );
        if (!peer_patch(self, patch, "M ", NULL))
            goto done;
        {
            FILE *raw = fopen(crlf_path, "rb");
            char bytes[64];
            size_t got = raw != NULL ? fread(bytes, 1U, sizeof(bytes), raw) : 0U;

            if (raw != NULL)
                fclose(raw);
            CHECK_INT(self, "patch crlf length", (long)(sizeof(crlf_after) - 1U), (long)got);
            CHECK_INT(
                self,
                "patch crlf bytes",
                0,
                got == sizeof(crlf_after) - 1U ? memcmp(bytes, crlf_after, sizeof(crlf_after) - 1U)
                                               : -1
            );
        }
        remove(crlf_path);
    }
    {
        char eof_path[PEER_PATH_BYTES];
        static const char eof_before[] = "alpha\nbeta";
        static const char eof_after[] = "alpha\nBETA\n";

        if (!case_path(
                self,
                self->request_workdir,
                "PATCH-EOF.TXT",
                self->environment.os2 ? '\\' : '/',
                eof_path,
                sizeof(eof_path)
            ))
            goto done;
        remove(eof_path);
        if (!peer_file_write(
                self,
                eof_path,
                view_of(eof_before, sizeof(eof_before) - 1U),
                REX_TRUE,
                2U
            ))
            goto done;
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Update File: %s\n@@\n-beta\n+BETA\n*** End of File\n*** End "
            "Patch\n",
            eof_path
        );
        if (!peer_patch(self, patch, "M ", NULL))
            goto done;
        {
            FILE *raw = fopen(eof_path, "rb");
            char bytes[64];
            size_t got = raw != NULL ? fread(bytes, 1U, sizeof(bytes), raw) : 0U;

            if (raw != NULL)
                fclose(raw);
            CHECK_INT(self, "patch eof length", (long)(sizeof(eof_after) - 1U), (long)got);
            CHECK_INT(
                self,
                "patch eof bytes",
                0,
                got == sizeof(eof_after) - 1U ? memcmp(bytes, eof_after, sizeof(eof_after) - 1U)
                                              : -1
            );
        }
        remove(eof_path);
    }
    {
        char encoded_path[PEER_PATH_BYTES];
        static const char encoded_after[] = "caf\xe9\n";

        if (!case_path(
                self,
                self->request_workdir,
                "PATCH-ENCODED.TXT",
                self->environment.os2 ? '\\' : '/',
                encoded_path,
                sizeof(encoded_path)
            ))
            goto done;
        remove(encoded_path);
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Add File: %s\n+caf\xc3\xa9\n*** End Patch\n",
            encoded_path
        );
        if (!peer_patch_encoded(self, patch, "windows-1252", "A ", NULL))
            goto done;
        {
            FILE *raw = fopen(encoded_path, "rb");
            char bytes[64];
            size_t got = raw != NULL ? fread(bytes, 1U, sizeof(bytes), raw) : 0U;

            if (raw != NULL)
                fclose(raw);
            CHECK_INT(self, "patch encoded length", (long)(sizeof(encoded_after) - 1U), (long)got);
            CHECK_INT(
                self,
                "patch encoded bytes",
                0,
                got == sizeof(encoded_after) - 1U
                    ? memcmp(bytes, encoded_after, sizeof(encoded_after) - 1U)
                    : -1
            );
        }
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Delete File: %s\n*** End Patch\n",
            encoded_path
        );
        if (!peer_patch(self, patch, "D ", NULL))
            goto done;
        remove(encoded_path);
    }
    {
        char insert_path[PEER_PATH_BYTES];

        if (!case_path(
                self,
                self->request_workdir,
                "PATCH-INSERT.TXT",
                self->environment.os2 ? '\\' : '/',
                insert_path,
                sizeof(insert_path)
            ))
            goto done;
        remove(insert_path);
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Add File: %s\n+a\n+b\n*** End Patch\n",
            insert_path
        );
        if (!peer_patch(self, patch, "A ", NULL))
            goto done;
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Update File: %s\n@@\n+new\n*** End Patch\n",
            insert_path
        );
        if (!peer_patch(self, patch, "M ", NULL))
            goto done;
        (void)peer_file_read(
            self,
            insert_path,
            0U,
            10U,
            "1: a\n2: b\n3: new\n\n(EOF reached, file has 3 lines)",
            3U,
            REX_TRUE,
            3U
        );
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Delete File: %s\n*** End Patch\n",
            insert_path
        );
        if (!peer_patch(self, patch, "D ", NULL))
            goto done;
        remove(insert_path);
    }
    {
        char multi_path[PEER_PATH_BYTES];

        if (!case_path(
                self,
                self->request_workdir,
                "PATCH-MULTI.TXT",
                self->environment.os2 ? '\\' : '/',
                multi_path,
                sizeof(multi_path)
            ))
            goto done;
        remove(multi_path);
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Add File: %s\n+a\n+b\n+c\n+d\n*** End Patch\n",
            multi_path
        );
        if (!peer_patch(self, patch, "A ", NULL))
            goto done;
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Update File: %s\n@@\n-a\n+A\n@@\n-c\n+C\n*** End Patch\n",
            multi_path
        );
        if (!peer_patch(self, patch, "M ", NULL))
            goto done;
        (void)peer_file_read(
            self,
            multi_path,
            0U,
            10U,
            "1: A\n2: b\n3: C\n4: d\n\n(EOF reached, file has 4 lines)",
            4U,
            REX_TRUE,
            4U
        );
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Delete File: %s\n*** End Patch\n",
            multi_path
        );
        if (!peer_patch(self, patch, "D ", NULL))
            goto done;
        remove(multi_path);
    }
    {
        char first[PEER_PATH_BYTES];
        char missing[PEER_PATH_BYTES];

        if (!case_path(
                self,
                self->request_workdir,
                "PATCH-PARTIAL.TXT",
                self->environment.os2 ? '\\' : '/',
                first,
                sizeof(first)
            )
            || !case_path(
                self,
                self->request_workdir,
                "PATCH-MISSING.TXT",
                self->environment.os2 ? '\\' : '/',
                missing,
                sizeof(missing)
            ))
            goto done;
        remove(first);
        remove(missing);
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Add File: %s\n+kept\n*** Update File: "
            "%s\n@@\n-missing\n+new\n*** End Patch\n",
            first,
            missing
        );
        if (!peer_patch(self, patch, "", "file_read_failed"))
            goto done;
        (void)peer_file_read(
            self,
            first,
            0U,
            10U,
            "1: kept\n\n(EOF reached, file has 1 lines)",
            1U,
            REX_TRUE,
            1U
        );
        remove(first);
        remove(missing);
    }
    {
        char nested[PEER_PATH_BYTES];
        char parent[PEER_PATH_BYTES];
        char parent_name[PEER_PATH_BYTES];

        if (!case_path(
                self,
                self->request_workdir,
                "PATCHDIR",
                self->environment.os2 ? '\\' : '/',
                parent,
                sizeof(parent)
            )
            || !build_path(
                parent,
                "NESTED.TXT",
                self->environment.os2 ? '\\' : '/',
                nested,
                sizeof(nested)
            ))
            goto done;
        snprintf(parent_name, sizeof(parent_name), "%s", parent);
        remove(nested);
        rmdir(parent_name);
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Add File: %s\n+nested\n*** End Patch\n",
            nested
        );
        if (!peer_patch(self, patch, "A ", NULL))
            goto done;
        (void)peer_file_read(
            self,
            nested,
            0U,
            10U,
            "1: nested\n\n(EOF reached, file has 1 lines)",
            1U,
            REX_TRUE,
            1U
        );
        snprintf(
            patch,
            sizeof(patch),
            "*** Begin Patch\n*** Delete File: %s\n*** End Patch\n",
            nested
        );
        if (!peer_patch(self, patch, "D ", NULL))
            goto done;
        remove(nested);
        rmdir(parent_name);
    }

done:
    remove(path);
}

static void test_file_tools(peer *self)
{
    static const char original[] = "alpha\nrepeat repeat\n";
    static const char before[] = "1: alpha\n2: repeat repeat\n\n(EOF reached, file has 2 lines)";
    static const char after[] = "1: omega\n2: repeat repeat\n\n(EOF reached, file has 2 lines)";
    char path[PEER_PATH_BYTES];

    if (!case_path(
            self,
            self->request_workdir,
            "FILE.TXT",
            self->environment.os2 ? '\\' : '/',
            path,
            sizeof(path)
        ))
        return;
    remove(path);
    if (!peer_file_write(self, path, view_of(original, sizeof(original) - 1U), REX_TRUE, 2U)
        || !peer_file_read(self, path, 0U, 10U, before, 2U, REX_TRUE, 2U)
        || !peer_file_edit(self, path, "missing", "unused", "file_old_string_not_found")
        || !peer_file_read(self, path, 0U, 10U, before, 2U, REX_TRUE, 2U)
        || !peer_file_edit(self, path, "repeat", "unused", "file_old_string_ambiguous")
        || !peer_file_read(self, path, 0U, 10U, before, 2U, REX_TRUE, 2U)
        || !peer_file_edit(self, path, "alpha", "omega", NULL))
        goto done;
    (void)peer_file_read(self, path, 0U, 10U, after, 2U, REX_TRUE, 2U);

done:
    remove(path);
}

static void test_file_upload_credit(peer *self)
{
    static const char line[] = "line-\xe2\x82\xac\n";
    enum {
        UPLOAD_LINES = 40000U
    };
    char path[PEER_PATH_BYTES];
    rex_buf content;
    rex_size index;
    FILE *file = NULL;

    if (!case_path(
            self,
            self->request_workdir,
            "UPLOAD.TXT",
            self->environment.os2 ? '\\' : '/',
            path,
            sizeof(path)
        ))
        return;
    rex_buf_init(&content);
    if (rex_buf_reserve(&content, (sizeof(line) - 1U) * UPLOAD_LINES, NULL) != REX_OK) {
        case_setup_fail(self, "cannot allocate upload fixture");
        goto done;
    }
    for (index = 0U; index < UPLOAD_LINES; ++index)
        memcpy(content.data + index * (sizeof(line) - 1U), line, sizeof(line) - 1U);
    content.len = (sizeof(line) - 1U) * UPLOAD_LINES;
    CHECK_INT(
        self,
        "file upload exceeds initial window",
        1,
        content.len > REX_YAMUX_INITIAL_WINDOW
    );
    remove(path);
    if (!peer_file_write(self, path, view_of(content.data, content.len), REX_TRUE, UPLOAD_LINES))
        goto done;
    file = fopen(path, "rb");
    if (!CHECK_INT(self, "open uploaded bytes", 1, file != NULL))
        goto done;
    for (index = 0U; index < content.len;) {
        rex_u8 bytes[4096];
        rex_size length = REX_MIN(sizeof(bytes), content.len - index);

        if (!CHECK_INT(self, "read uploaded bytes", length, fread(bytes, 1U, length, file))
            || !CHECK_INT(self, "uploaded bytes", 0, memcmp(bytes, content.data + index, length)))
            goto done;
        index += length;
    }
    CHECK_INT(self, "upload has no trailing bytes", EOF, fgetc(file));
    CHECK_INT(self, "upload byte read error", 0, ferror(file));
    if (!peer_file_read(
            self,
            path,
            0U,
            2U,
            "1: line-\xe2\x82\xac\n2: line-\xe2\x82\xac\n\n(showing lines 1-2; total lines "
            "unknown)",
            2U,
            REX_FALSE,
            0U
        ))
        goto done;
    (void)peer_file_read(
        self,
        path,
        UPLOAD_LINES,
        2U,
        "40000: line-\xe2\x82\xac\n\n(EOF reached, file has 40000 lines)",
        1U,
        REX_TRUE,
        UPLOAD_LINES
    );

done:
    if (file != NULL)
        CHECK_INT(self, "close uploaded bytes", 0, fclose(file));
    rex_buf_free(&content);
    remove(path);
}

static void transfer_capture_error(peer *self, rex_buf *body, char *code, rex_size capacity)
{
    rex_arena arena;
    rex_wire_ErrorReply error;
    int decoded;

    if (code == NULL || capacity == 0U) {
        dump_wire_error(self, __FILE__, __LINE__, "transfer", view_of(body->data, body->len));
        return;
    }
    rex_arena_init(&arena);
    memset(&error, 0, sizeof(error));
    decoded = rex_wire_ErrorReply_decode(
                  view_of(body->data, body->len),
                  &error,
                  &arena,
                  self->protocol_minor,
                  NULL
              )
              == REX_OK;
    if (!decoded) {
        rex_arena_reset(&arena);
        dump_wire_error(self, __FILE__, __LINE__, "transfer", view_of(body->data, body->len));
        return;
    }
    if (error.code.len < capacity) {
        memcpy(code, error.code.data, error.code.len);
        code[error.code.len] = '\0';
    } else {
        FAIL(self, "transfer error code is too long");
    }
    rex_arena_reset(&arena);
}

static int transfer_open_error(peer *self, rex_message_kind kind, const char *expected_code)
{
    rex_u32 stream_id = 0U;
    rex_u8 malformed = 0xFFU;
    rex_buf body;
    char code[PEER_MAX_ID];
    int ok;

    if (!peer_open_stream(self, &stream_id))
        return 0;
    rex_buf_init(&body);
    if (rex_buf_append(&body, &malformed, 1U, NULL) != REX_OK
        || !peer_send(self, stream_id, kind, &body)) {
        FAIL(self, "cannot send malformed transfer open");
        rex_buf_free(&body);
        return 0;
    }
    rex_buf_free(&body);
    ok = read_error_code(self, stream_id, code, sizeof(code))
         && CHECK_TEXT(self, "malformed transfer open error", expected_code, code);
    if (ok)
        read_stream_close(self, stream_id, PEER_EXEC_TIMEOUT_MS);
    return ok;
}

static void test_transfer_malformed_open(peer *self)
{
    CHECK_INT(
        self,
        "malformed ExportOpen rejected",
        1,
        transfer_open_error(self, REX_MSG_EXPORT_OPEN, "bad_request")
    );
    CHECK_INT(
        self,
        "malformed ImportOpen rejected",
        1,
        transfer_open_error(self, REX_MSG_IMPORT_OPEN, "bad_request")
    );
}

static int peer_transfer_full(
    peer *self,
    const char *const *sources,
    unsigned source_count,
    const char *destination,
    rex_wire_TransferMode mode,
    rex_wire_TransferOverwrite overwrite,
    rex_wire_TransferSymlinkMode symlink_mode,
    const char *const *excludes,
    unsigned exclude_count,
    rex_bool create_parent,
    rex_wire_TransferComplete *complete,
    rex_arena *complete_arena,
    char *error_code,
    rex_size error_capacity
)
{
    rex_wire_ExportOpen export_open;
    rex_wire_Roots roots;
    rex_wire_ImportOpen import_open;
    rex_str source_items[4];
    rex_str exclude_items[4];
    rex_arena arena;
    rex_buf body;
    rex_message_kind kind = REX_MSG_ERROR;
    rex_u32 source_stream = 0U;
    rex_u32 destination_stream = 0U;
    rex_wire_TransferWarning *source_warnings = NULL;
    rex_size source_warning_count = 0U;
    unsigned index;
    int ok = 0;

    if (source_count == 0U || source_count > 4U || exclude_count > 4U) {
        FAIL(self, "invalid transfer source or exclude count");
        return 0;
    }
    if (error_code != NULL && error_capacity > 0U)
        error_code[0] = '\0';
    for (index = 0U; index < source_count; ++index)
        source_items[index] = str_of(sources[index]);
    for (index = 0U; index < exclude_count; ++index)
        exclude_items[index] = str_of(excludes[index]);
    memset(&export_open, 0, sizeof(export_open));
    export_open.transfer_id = str_of("peer-transfer");
    export_open.sources.items = source_items;
    export_open.sources.count = source_count;
    export_open.symlink_mode = symlink_mode;
    export_open.exclude.items = (exclude_count != 0U) ? exclude_items : NULL;
    export_open.exclude.count = exclude_count;
    export_open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    if (!peer_open_stream(self, &source_stream))
        return 0;
    rex_buf_init(&body);
    if (rex_wire_ExportOpen_write(&body, &export_open, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, source_stream, REX_MSG_EXPORT_OPEN, &body)) {
        FAIL(self, "cannot send ExportOpen");
        rex_buf_free(&body);
        return 0;
    }
    rex_buf_free(&body);
    rex_buf_init(&body);
    if (!peer_read(self, source_stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        return 0;
    }
    if (kind != REX_MSG_ROOTS) {
        if (kind == REX_MSG_ERROR)
            transfer_capture_error(self, &body, error_code, error_capacity);
        else
            FAIL(self, "expected transfer roots");
        rex_buf_free(&body);
        return 0;
    }
    rex_arena_init(&arena);
    memset(&roots, 0, sizeof(roots));
    if (rex_wire_Roots_decode(
            view_of(body.data, body.len),
            &roots,
            &arena,
            self->protocol_minor,
            NULL
        )
        != REX_OK) {
        rex_arena_reset(&arena);
        rex_buf_free(&body);
        FAIL(self, "cannot decode Roots");
        return 0;
    }
    rex_buf_free(&body);

    memset(&import_open, 0, sizeof(import_open));
    import_open.transfer_id = str_of("peer-transfer");
    import_open.destination = str_of(destination);
    import_open.mode = mode;
    import_open.overwrite = overwrite;
    import_open.create_parent = create_parent;
    import_open.roots = roots.roots;
    import_open.source_endpoint_id = roots.source_endpoint_id;
    import_open.compression = roots.compression;
    import_open.has_destination_symlink_mode = REX_TRUE;
    import_open.destination_symlink_mode = REX_WIRE_TRANSFER_DESTINATION_SYMLINK_MODE_FOLLOW;
    if (!peer_open_stream(self, &destination_stream))
        goto done;
    rex_buf_init(&body);
    if (rex_wire_ImportOpen_write(&body, &import_open, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, destination_stream, REX_MSG_IMPORT_OPEN, &body)) {
        FAIL(self, "cannot send ImportOpen");
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);
    rex_buf_init(&body);
    if (!peer_read(self, destination_stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        goto done;
    }
    if (kind != REX_MSG_TRANSFER_ACCEPT) {
        if (kind == REX_MSG_ERROR)
            transfer_capture_error(self, &body, error_code, error_capacity);
        else
            FAIL(self, "expected transfer accept");
        rex_buf_free(&body);
        goto done;
    }
    if (!peer_send(self, source_stream, REX_MSG_TRANSFER_ACCEPT, &body)) {
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);

    for (;;) {
        rex_buf_init(&body);
        if (!peer_read(self, source_stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
            rex_buf_free(&body);
            goto done;
        }
        if (kind == REX_MSG_ERROR) {
            transfer_capture_error(self, &body, error_code, error_capacity);
            rex_buf_free(&body);
            goto done;
        }
        if (kind == REX_MSG_TRANSFER_COMPLETE) {
            rex_wire_TransferComplete source_complete;

            memset(&source_complete, 0, sizeof(source_complete));
            if (rex_wire_TransferComplete_decode(
                    view_of(body.data, body.len),
                    &source_complete,
                    &arena,
                    self->protocol_minor,
                    NULL
                )
                == REX_OK) {
                source_warnings = (rex_wire_TransferWarning *)source_complete.warnings.items;
                source_warning_count = source_complete.warnings.count;
            }
        }
        if (!peer_send(self, destination_stream, kind, &body)) {
            rex_buf_free(&body);
            goto done;
        }
        rex_buf_free(&body);
        if (kind == REX_MSG_TRANSFER_COMPLETE)
            break;
    }

    rex_buf_init(&body);
    if (!peer_read(self, destination_stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        goto done;
    }
    if (kind == REX_MSG_ERROR) {
        transfer_capture_error(self, &body, error_code, error_capacity);
        rex_buf_free(&body);
        goto done;
    }
    if (kind != REX_MSG_TRANSFER_COMPLETE) {
        CHECK_INT(self, "transfer destination completion kind", REX_MSG_TRANSFER_COMPLETE, kind);
        rex_buf_free(&body);
        goto done;
    }
    if (complete != NULL) {
        rex_arena local_arena;
        rex_arena *arena_ptr = complete_arena;

        if (arena_ptr == NULL) {
            rex_arena_init(&local_arena);
            arena_ptr = &local_arena;
        }
        memset(complete, 0, sizeof(*complete));
        if (rex_wire_TransferComplete_decode(
                view_of(body.data, body.len),
                complete,
                arena_ptr,
                self->protocol_minor,
                NULL
            )
            != REX_OK)
            FAIL(self, "cannot decode TransferComplete");
        if (complete_arena != NULL && source_warning_count != 0U) {
            rex_size total = complete->warnings.count + source_warning_count;
            rex_wire_TransferWarning *items = (rex_wire_TransferWarning *)
                rex_arena_alloc(complete_arena, total * sizeof(rex_wire_TransferWarning), 8U, NULL);

            if (items != NULL) {
                rex_size source_index;
                rex_size destination_count = complete->warnings.count;

                memset(items, 0, total * sizeof(rex_wire_TransferWarning));
                if (destination_count != 0U)
                    memcpy(
                        items,
                        complete->warnings.items,
                        destination_count * sizeof(rex_wire_TransferWarning)
                    );
                for (source_index = 0U; source_index < source_warning_count; ++source_index) {
                    rex_wire_TransferWarning *target = &items[destination_count + source_index];
                    rex_wire_TransferWarning *origin = &source_warnings[source_index];
                    char *code =
                        (char *)rex_arena_alloc(complete_arena, origin->code.len + 1U, 1U, NULL);
                    char *message =
                        (char *)rex_arena_alloc(complete_arena, origin->message.len + 1U, 1U, NULL);

                    if (code == NULL || message == NULL)
                        break;
                    memcpy(code, origin->code.data, origin->code.len);
                    code[origin->code.len] = '\0';
                    memcpy(message, origin->message.data, origin->message.len);
                    message[origin->message.len] = '\0';
                    target->code = str_of(code);
                    target->message = str_of(message);
                }
                complete->warnings.items = items;
                complete->warnings.count = destination_count + source_index;
            }
        }
        if (complete_arena == NULL)
            rex_arena_reset(&local_arena);
    }
    rex_buf_free(&body);
    ok = 1;

done:
    rex_arena_reset(&arena);
    return ok;
}

static int peer_transfer(
    peer *self,
    const char *source,
    const char *destination,
    rex_wire_TransferMode mode,
    rex_wire_TransferOverwrite overwrite,
    rex_wire_TransferSymlinkMode symlink_mode,
    const char *exclude,
    rex_wire_TransferComplete *complete
)
{
    const char *sources[1];
    const char *excludes[1];

    sources[0] = source;
    if (exclude != NULL)
        excludes[0] = exclude;
    return peer_transfer_full(
        self,
        sources,
        1U,
        destination,
        mode,
        overwrite,
        symlink_mode,
        (exclude != NULL) ? excludes : NULL,
        (exclude != NULL) ? 1U : 0U,
        REX_TRUE,
        complete,
        NULL,
        NULL,
        0U
    );
}

static int peer_transfer_path(
    peer *self,
    const char *source,
    const char *destination,
    rex_wire_TransferMode mode,
    rex_bool create_parent,
    rex_wire_TransferComplete *complete,
    char *error_code,
    rex_size error_capacity
)
{
    const char *sources[1];

    sources[0] = source;
    return peer_transfer_full(
        self,
        sources,
        1U,
        destination,
        mode,
        REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
        NULL,
        0U,
        create_parent,
        complete,
        NULL,
        error_code,
        error_capacity
    );
}

static int peer_transfer_file_into_directory(
    peer *self,
    const char *source,
    const char *basename,
    const char *destination,
    const char *expected_text
)
{
    rex_wire_TransferComplete complete;
    char error_code[PEER_MAX_ID];
    char expected[PEER_PATH_BYTES];
    char text[64];
    char separator = self->environment.os2 ? '\\' : '/';

    if (!peer_transfer_path(
            self,
            source,
            destination,
            REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY,
            REX_FALSE,
            &complete,
            error_code,
            sizeof(error_code)
        ))
        return 0;
    if (!CHECK_INT(self, "transfer into directory files", 1, (long)complete.files))
        return 0;
    if (!case_path(self, destination, basename, separator, expected, sizeof(expected))
        || !peer_read_text(expected, text, sizeof(text))) {
        FAIL(self, "cannot read the transferred file");
        return 0;
    }
    if (!CHECK_TEXT(self, "transfer path text", expected_text, text))
        return 0;
    remove(expected);
    return 1;
}

static int peer_write_text(peer *self, const char *path, const char *text)
{
    FILE *file = fopen(path, "w");
    int ok;

    if (file == NULL) {
        case_setup_fail(self, "cannot open text fixture");
        return 0;
    }
    ok = fputs(text, file) != EOF;
    if (fclose(file) != 0)
        ok = 0;
    if (!ok) {
        case_setup_fail(self, "cannot write text fixture");
        return 0;
    }
    return 1;
}

static int peer_read_text(const char *path, char *out, rex_size capacity)
{
    FILE *file;
    rex_size length;
    int ok;

    if (capacity == 0U)
        return 0;
    out[0] = '\0';
    file = fopen(path, "r");
    if (file == NULL)
        return 0;
    length = (rex_size)fread(out, 1U, capacity - 1U, file);
    out[length] = '\0';
    ok = !ferror(file);
    if (fclose(file) != 0)
        ok = 0;
    return ok;
}

static void test_fs_case_equal(peer *self)
{
#if defined(REX_PLATFORM_OS2)
    CHECK_INT(self, "os2 name case", 1, rex_fs_name_equal("Client", "client"));
    CHECK_INT(
        self,
        "os2 path case",
        1,
        rex_fs_path_overlap("C:\\Work\\Out", "c:\\work\\out\\file")
    );
    CHECK_INT(
        self,
        "os2 path distinct",
        0,
        rex_fs_path_overlap("C:\\Work\\Out", "C:\\Work\\Other")
    );
#else
    CHECK_INT(self, "posix name case", 0, rex_fs_name_equal("Client", "client"));
    CHECK_INT(self, "posix path case", 0, rex_fs_path_overlap("/tmp/Out", "/tmp/out/file"));
    CHECK_INT(self, "posix path prefix", 1, rex_fs_path_overlap("/tmp/Out", "/tmp/Out/file"));
#endif
}

static void test_transfer_destination_error_partial(peer *self)
{
    char source[PEER_PATH_BYTES];
    char destination[PEER_PATH_BYTES];
    char separator = self->environment.os2 ? '\\' : '/';
    char code[64];
    char text[64];
    rex_wire_ExportOpen export_open;
    rex_wire_Roots roots;
    rex_wire_ImportOpen import_open;
    rex_wire_TransferAccept accept;
    rex_wire_RootStart root_start;
    rex_wire_EntryStart entry;
    rex_wire_ErrorReply peer_error;
    rex_wire_ErrorReply reply;
    rex_str source_items[1];
    rex_arena roots_arena;
    rex_arena accept_arena;
    rex_arena reply_arena;
    rex_buf body;
    rex_message_kind kind = REX_MSG_ERROR;
    rex_u32 source_stream = 0U;
    rex_u32 destination_stream = 0U;

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-partial-source.txt",
            separator,
            source,
            sizeof(source)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-partial-destination",
            separator,
            destination,
            sizeof(destination)
        )) {
        return;
    }
    remove(destination);
    if (!peer_write_text(self, source, "partial transfer source"))
        return;
    rex_arena_init(&roots_arena);
    rex_arena_init(&accept_arena);
    rex_arena_init(&reply_arena);
    memset(&roots, 0, sizeof(roots));
    memset(&accept, 0, sizeof(accept));
    memset(&reply, 0, sizeof(reply));

    source_items[0] = str_of(source);
    memset(&export_open, 0, sizeof(export_open));
    export_open.transfer_id = str_of("peer-transfer");
    export_open.sources.items = source_items;
    export_open.sources.count = 1U;
    export_open.symlink_mode = REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE;
    export_open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    if (!peer_open_stream(self, &source_stream))
        goto done;
    rex_buf_init(&body);
    if (rex_wire_ExportOpen_write(&body, &export_open, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, source_stream, REX_MSG_EXPORT_OPEN, &body)) {
        FAIL(self, "cannot send partial ExportOpen");
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);

    rex_buf_init(&body);
    if (!peer_read(self, source_stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        goto done;
    }
    if (kind != REX_MSG_ROOTS) {
        if (kind == REX_MSG_ERROR)
            dump_wire_error(
                self,
                __FILE__,
                __LINE__,
                "partial export",
                view_of(body.data, body.len)
            );
        rex_buf_free(&body);
        goto done;
    }
    if (rex_wire_Roots_decode(
            view_of(body.data, body.len),
            &roots,
            &roots_arena,
            self->protocol_minor,
            NULL
        )
        != REX_OK) {
        rex_buf_free(&body);
        FAIL(self, "cannot decode partial Roots");
        goto done;
    }
    rex_buf_free(&body);

    memset(&import_open, 0, sizeof(import_open));
    import_open.transfer_id = str_of("peer-transfer");
    import_open.destination = str_of(destination);
    import_open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
    import_open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_MERGE;
    import_open.create_parent = REX_TRUE;
    import_open.roots = roots.roots;
    import_open.source_endpoint_id = roots.source_endpoint_id;
    import_open.compression = roots.compression;
    if (!peer_open_stream(self, &destination_stream))
        goto done;
    rex_buf_init(&body);
    if (rex_wire_ImportOpen_write(&body, &import_open, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, destination_stream, REX_MSG_IMPORT_OPEN, &body)) {
        FAIL(self, "cannot send partial ImportOpen");
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);

    rex_buf_init(&body);
    if (!peer_read(self, destination_stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        goto done;
    }
    if (kind != REX_MSG_TRANSFER_ACCEPT) {
        if (kind == REX_MSG_ERROR)
            dump_wire_error(
                self,
                __FILE__,
                __LINE__,
                "partial import",
                view_of(body.data, body.len)
            );
        rex_buf_free(&body);
        goto done;
    }
    if (!peer_send(self, source_stream, REX_MSG_TRANSFER_ACCEPT, &body)) {
        rex_buf_free(&body);
        goto done;
    }
    if (rex_wire_TransferAccept_decode(
            view_of(body.data, body.len),
            &accept,
            &accept_arena,
            self->protocol_minor,
            NULL
        )
        != REX_OK) {
        rex_buf_free(&body);
        FAIL(self, "cannot decode partial TransferAccept");
        goto done;
    }
    rex_buf_free(&body);

    memset(&root_start, 0, sizeof(root_start));
    root_start.root_index = 0U;
    root_start.name = ((rex_str *)accept.root_plan.items)[0];
    rex_buf_init(&body);
    if (rex_wire_RootStart_write(&body, &root_start, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, destination_stream, REX_MSG_ROOT_START, &body)) {
        FAIL(self, "cannot send partial RootStart");
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);

    memset(&entry, 0, sizeof(entry));
    entry.root_index = 0U;
    entry.rel_path = str_of("");
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    entry.size = 16U;
    rex_buf_init(&body);
    if (rex_wire_EntryStart_write(&body, &entry, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, destination_stream, REX_MSG_ENTRY_START, &body)) {
        FAIL(self, "cannot send partial EntryStart");
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);

    rex_buf_init(&body);
    if (rex_buf_append(&body, "part", 4U, NULL) != REX_OK
        || !peer_send(self, destination_stream, REX_MSG_RAW_DATA, &body)) {
        FAIL(self, "cannot send partial raw data");
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);

    memset(&peer_error, 0, sizeof(peer_error));
    peer_error.kind = str_of("invalid_input");
    peer_error.code = str_of("transfer_source_unsupported");
    peer_error.message = str_of("peer source failed");
    rex_buf_init(&body);
    if (rex_wire_ErrorReply_write(&body, &peer_error, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, destination_stream, REX_MSG_ERROR, &body)) {
        FAIL(self, "cannot send partial source error");
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);

    rex_buf_init(&body);
    if (!peer_read(self, destination_stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        goto done;
    }
    CHECK_INT(self, "partial reply kind", REX_MSG_ERROR, kind);
    if (kind != REX_MSG_ERROR) {
        rex_buf_free(&body);
        goto done;
    }
    if (rex_wire_ErrorReply_decode(
            view_of(body.data, body.len),
            &reply,
            &reply_arena,
            self->protocol_minor,
            NULL
        )
        != REX_OK) {
        rex_buf_free(&body);
        FAIL(self, "cannot decode partial destination error");
        goto done;
    }
    rex_buf_free(&body);

    CHECK_INT(self, "partial error has transfer", 1, reply.has_transfer_result);
    CHECK_INT(
        self,
        "partial outcome",
        REX_WIRE_TRANSFER_OUTCOME_KIND_SNAPSHOT,
        reply.transfer_result.outcome.kind
    );
    CHECK_INT(
        self,
        "partial destination state",
        REX_WIRE_DESTINATION_STATE_PARTIAL,
        reply.transfer_result.outcome.value.as_snapshot.destination_state
    );
    CHECK_INT(
        self,
        "partial bytes",
        4,
        (long)reply.transfer_result.outcome.value.as_snapshot.bytes
    );
    CHECK_INT(
        self,
        "partial files",
        0,
        (long)reply.transfer_result.outcome.value.as_snapshot.files
    );
    if (reply.code.len < sizeof(code)) {
        memcpy(code, reply.code.data, reply.code.len);
        code[reply.code.len] = '\0';
        CHECK_TEXT(self, "partial error code", "transfer_source_unsupported", code);
    } else {
        FAIL(self, "partial error code is too long");
    }
    CHECK_INT(self, "partial destination text", 1, peer_read_text(destination, text, sizeof(text)));
    CHECK_TEXT(self, "partial destination content", "part", text);

done:
    remove(source);
    remove(destination);
    rex_arena_reset(&reply_arena);
    rex_arena_reset(&accept_arena);
    rex_arena_reset(&roots_arena);
}

#if !defined(REX_PLATFORM_OS2)
static int transfer_has_warning(const rex_wire_TransferComplete *complete, const char *code)
{
    rex_wire_TransferWarning *items = (rex_wire_TransferWarning *)complete->warnings.items;
    rex_size length = strlen(code);
    rex_size index;

    for (index = 0U; index < complete->warnings.count; ++index) {
        if (items[index].code.len == length && memcmp(items[index].code.data, code, length) == 0)
            return 1;
    }
    return 0;
}
#endif

static void test_transfer_overwrite_modes(peer *self)
{
    char source[PEER_PATH_BYTES];
    char destination[PEER_PATH_BYTES];
    char source_dir[PEER_PATH_BYTES];
    char destination_dir[PEER_PATH_BYTES];
    char file[PEER_PATH_BYTES];
    char text[64];
    char error_code[64];
    char separator = self->environment.os2 ? '\\' : '/';
    const char *single[1];
    rex_wire_TransferComplete complete;

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-overwrite-source.txt",
            separator,
            source,
            sizeof(source)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-overwrite-destination.txt",
            separator,
            destination,
            sizeof(destination)
        )) {
        return;
    }
    remove(source);
    remove(destination);
    if (!peer_write_text(self, source, "new"))
        return;
    if (!peer_write_text(self, destination, "old"))
        return;
    single[0] = source;
    error_code[0] = '\0';
    CHECK_INT(
        self,
        "overwrite fail rejected",
        0,
        peer_transfer_full(
            self,
            single,
            1U,
            destination,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_FAIL,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            0U,
            REX_FALSE,
            NULL,
            NULL,
            error_code,
            sizeof(error_code)
        )
    );
    CHECK_TEXT(self, "overwrite fail code", "transfer_destination_exists", error_code);
    CHECK_INT(
        self,
        "overwrite fail keeps destination",
        1,
        peer_read_text(destination, text, sizeof(text))
    );
    CHECK_TEXT(self, "overwrite fail text", "old", text);

    CHECK_INT(
        self,
        "overwrite merge accepted",
        1,
        peer_transfer_full(
            self,
            single,
            1U,
            destination,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            0U,
            REX_FALSE,
            NULL,
            NULL,
            NULL,
            0U
        )
    );
    CHECK_INT(self, "overwrite merge read", 1, peer_read_text(destination, text, sizeof(text)));
    CHECK_TEXT(self, "overwrite merge text", "new", text);

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-replace-source-dir",
            separator,
            source_dir,
            sizeof(source_dir)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-replace-destination-dir",
            separator,
            destination_dir,
            sizeof(destination_dir)
        ))
        return;
    if (case_path(self, source_dir, "kept.txt", separator, file, sizeof(file)))
        remove(file);
    if (case_path(self, destination_dir, "stale.txt", separator, file, sizeof(file)))
        remove(file);
    peer_rmdir(source_dir);
    peer_rmdir(destination_dir);
    if (!case_mkdir(self, source_dir) || !case_mkdir(self, destination_dir)) {
        return;
    }
    if (!case_path(self, source_dir, "kept.txt", separator, file, sizeof(file))
        || !peer_write_text(self, file, "kept"))
        return;
    if (!case_path(self, destination_dir, "stale.txt", separator, file, sizeof(file))
        || !peer_write_text(self, file, "stale"))
        return;
    single[0] = source_dir;
    CHECK_INT(
        self,
        "overwrite replace accepted",
        1,
        peer_transfer_full(
            self,
            single,
            1U,
            destination_dir,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_REPLACE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            0U,
            REX_FALSE,
            &complete,
            NULL,
            NULL,
            0U
        )
    );
    CHECK_INT(
        self,
        "overwrite replace state",
        REX_WIRE_DESTINATION_STATE_REPLACED,
        complete.destination_state
    );
    if (case_path(self, destination_dir, "kept.txt", separator, file, sizeof(file))) {
        CHECK_INT(self, "overwrite replace kept", 1, peer_read_text(file, text, sizeof(text)));
        CHECK_TEXT(self, "overwrite replace kept text", "kept", text);
        remove(file);
    }
    if (case_path(self, destination_dir, "stale.txt", separator, file, sizeof(file))) {
        FILE *stale = fopen(file, "rb");

        CHECK_INT(self, "overwrite replace stale absent", 0, stale != NULL);
        if (stale != NULL) {
            fclose(stale);
            remove(file);
        }
    }
    if (case_path(self, source_dir, "kept.txt", separator, file, sizeof(file)))
        remove(file);
    peer_rmdir(source_dir);
    peer_rmdir(destination_dir);
    remove(source);
    remove(destination);
}

static void test_transfer_symlink_modes(peer *self)
{
#if defined(REX_PLATFORM_OS2)
    case_skip(self, "OS/2 has no symlink support");
#else
    static const rex_wire_TransferSymlinkMode modes[] = {
        REX_WIRE_TRANSFER_SYMLINK_MODE_FOLLOW,
        REX_WIRE_TRANSFER_SYMLINK_MODE_SKIP,
        REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE
    };
    static const char *names[] = {"target.txt", "real", "real/nested.txt", "file-link", "dir-link"};
    char source[PEER_PATH_BYTES];
    char destination[PEER_PATH_BYTES];
    char source_paths[5][PEER_PATH_BYTES];
    char destination_paths[5][PEER_PATH_BYTES];
    const char *sources[1];
    unsigned index;
    unsigned mode_index;

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-symlink-source",
            '/',
            source,
            sizeof(source)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-symlink-destination",
            '/',
            destination,
            sizeof(destination)
        )) {
        return;
    }
    for (index = 0U; index < REX_ARRAY_SIZE(names); ++index) {
        if (!case_path(
                self,
                source,
                names[index],
                '/',
                source_paths[index],
                sizeof(source_paths[index])
            )
            || !case_path(
                self,
                destination,
                names[index],
                '/',
                destination_paths[index],
                sizeof(destination_paths[index])
            )) {
            return;
        }
    }
    if (!case_mkdir(self, source) || !case_mkdir(self, source_paths[1])) {
        goto cleanup;
    }
    if (!peer_write_text(self, source_paths[0], "file target")
        || !peer_write_text(self, source_paths[2], "directory target"))
        goto cleanup;
    if (symlink("target.txt", source_paths[3]) != 0 || symlink("real", source_paths[4]) != 0) {
        case_setup_fail(self, "cannot create transfer source symlinks");
        goto cleanup;
    }
    sources[0] = source;
    for (mode_index = 0U; mode_index < REX_ARRAY_SIZE(modes); ++mode_index) {
        rex_wire_TransferSymlinkMode mode = modes[mode_index];
        rex_wire_TransferComplete complete;
        rex_arena arena;

        rex_arena_init(&arena);
        if (CHECK_INT(
                self,
                "symlink directory transfer",
                1,
                peer_transfer_full(
                    self,
                    sources,
                    1U,
                    destination,
                    REX_WIRE_TRANSFER_MODE_EXACT,
                    REX_WIRE_TRANSFER_OVERWRITE_MERGE,
                    mode,
                    NULL,
                    0U,
                    REX_TRUE,
                    &complete,
                    &arena,
                    NULL,
                    0U
                )
            )) {
            char text[64];

            CHECK_INT(
                self,
                "symlink skip warning",
                mode == REX_WIRE_TRANSFER_SYMLINK_MODE_SKIP,
                transfer_has_warning(&complete, "transfer_skipped_symlink")
            );
            CHECK_INT(
                self,
                "symlink transfer bytes",
                (strlen("file target") + strlen("directory target"))
                    * (mode == REX_WIRE_TRANSFER_SYMLINK_MODE_FOLLOW ? 2U : 1U),
                complete.bytes
            );
            for (index = 3U; index < REX_ARRAY_SIZE(names); ++index) {
                rex_fs_meta meta;
                rex_fs_error error;
                rex_result result = rex_fs_lstat(destination_paths[index], &meta, &error);

                if (mode == REX_WIRE_TRANSFER_SYMLINK_MODE_SKIP) {
                    CHECK_INT(self, "skipped link absent", 1, result != REX_OK);
                    CHECK_INT(self, "skipped link missing", REX_FS_REASON_NOT_FOUND, error.reason);
                } else if (CHECK_INT(self, "transferred link exists", REX_OK, result)) {
                    CHECK_INT(
                        self,
                        "transferred link kind",
                        mode == REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE
                            ? REX_FS_KIND_SYMLINK
                            : (index == 3U ? REX_FS_KIND_FILE : REX_FS_KIND_DIRECTORY),
                        meta.kind
                    );
                    if (mode == REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE
                        && CHECK_INT(
                            self,
                            "preserved link target readable",
                            REX_OK,
                            rex_fs_readlink(destination_paths[index], text, sizeof(text), NULL)
                        ))
                        CHECK_TEXT(
                            self,
                            "preserved link target",
                            index == 3U ? "target.txt" : "real",
                            text
                        );
                }
            }
            if (mode == REX_WIRE_TRANSFER_SYMLINK_MODE_FOLLOW) {
                char nested[PEER_PATH_BYTES];

                if (CHECK_INT(
                        self,
                        "followed file readable",
                        1,
                        peer_read_text(destination_paths[3], text, sizeof(text))
                    ))
                    CHECK_TEXT(self, "followed file content", "file target", text);
                if (case_path(self, destination_paths[4], "nested.txt", '/', nested, sizeof(nested))
                    && CHECK_INT(
                        self,
                        "followed directory child readable",
                        1,
                        peer_read_text(nested, text, sizeof(text))
                    ))
                    CHECK_TEXT(self, "followed directory child content", "directory target", text);
            }
        }
        rex_arena_reset(&arena);
        /* Remove links before targets. Never descend into a preserved link. */
        {
            rex_fs_meta meta;
            char nested[PEER_PATH_BYTES];

            if (rex_fs_lstat(destination_paths[4], &meta, NULL) == REX_OK
                && meta.kind == REX_FS_KIND_DIRECTORY) {
                if (case_path(
                        self,
                        destination_paths[4],
                        "nested.txt",
                        '/',
                        nested,
                        sizeof(nested)
                    ))
                    remove(nested);
                peer_rmdir(destination_paths[4]);
            } else {
                remove(destination_paths[4]);
            }
        }
        remove(destination_paths[3]);
        remove(destination_paths[2]);
        peer_rmdir(destination_paths[1]);
        remove(destination_paths[0]);
        peer_rmdir(destination);
    }

cleanup:
    remove(source_paths[4]);
    remove(source_paths[3]);
    remove(source_paths[2]);
    peer_rmdir(source_paths[1]);
    remove(source_paths[0]);
    peer_rmdir(source);
#endif
}

static void test_transfer_special_files(peer *self)
{
#if defined(REX_PLATFORM_OS2)
    case_skip(self, "OS/2 has no FIFO support");
#else
    char source[PEER_PATH_BYTES];
    char destination[PEER_PATH_BYTES];
    char source_dir[PEER_PATH_BYTES];
    char destination_dir[PEER_PATH_BYTES];
    char file[PEER_PATH_BYTES];
    char text[64];
    char error_code[64];
    char separator = '/';
    const char *single[1];
    rex_wire_TransferComplete complete;
    rex_arena complete_arena;

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-special-root.fifo",
            separator,
            source,
            sizeof(source)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-special-root-destination",
            separator,
            destination,
            sizeof(destination)
        )) {
        return;
    }
    remove(source);
    if (mkfifo(source, 0600) != 0) {
        case_setup_fail(self, "cannot create special root fifo");
        return;
    }
    single[0] = source;
    error_code[0] = '\0';
    CHECK_INT(
        self,
        "special root rejected",
        0,
        peer_transfer_full(
            self,
            single,
            1U,
            destination,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            0U,
            REX_TRUE,
            NULL,
            NULL,
            error_code,
            sizeof(error_code)
        )
    );
    CHECK_TEXT(self, "special root code", "transfer_source_unsupported", error_code);
    remove(source);

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-special-source-dir",
            separator,
            source_dir,
            sizeof(source_dir)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-special-destination-dir",
            separator,
            destination_dir,
            sizeof(destination_dir)
        ))
        return;
    if (case_path(self, source_dir, "regular.txt", separator, file, sizeof(file)))
        remove(file);
    if (case_path(self, source_dir, "skip.fifo", separator, file, sizeof(file)))
        remove(file);
    peer_rmdir(source_dir);
    if (!case_mkdir(self, source_dir)) {
        return;
    }
    if (!case_path(self, source_dir, "regular.txt", separator, file, sizeof(file))
        || !peer_write_text(self, file, "regular"))
        return;
    if (case_path(self, source_dir, "skip.fifo", separator, file, sizeof(file))
        && mkfifo(file, 0600) != 0) {
        case_setup_fail(self, "cannot create skipped fifo");
        return;
    }
    single[0] = source_dir;
    rex_arena_init(&complete_arena);
    CHECK_INT(
        self,
        "special child accepted",
        1,
        peer_transfer_full(
            self,
            single,
            1U,
            destination_dir,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            0U,
            REX_TRUE,
            &complete,
            &complete_arena,
            NULL,
            0U
        )
    );
    CHECK_INT(self, "special child files", 1, (long)complete.files);
    CHECK_INT(
        self,
        "special child warning",
        1,
        transfer_has_warning(&complete, "transfer_skipped_unsupported_entry")
    );
    CHECK_INT(self, "special warning alignment", 0, (rex_size)(void *)complete.warnings.items % 8U);
    if (case_path(self, destination_dir, "regular.txt", separator, file, sizeof(file))) {
        CHECK_INT(self, "special child regular", 1, peer_read_text(file, text, sizeof(text)));
        CHECK_TEXT(self, "special child regular text", "regular", text);
        remove(file);
    }
    if (case_path(self, destination_dir, "skip.fifo", separator, file, sizeof(file))) {
        FILE *fifo = fopen(file, "rb");

        CHECK_INT(self, "special child fifo absent", 0, fifo != NULL);
        if (fifo != NULL) {
            fclose(fifo);
            remove(file);
        }
    }
    rex_arena_reset(&complete_arena);
    peer_rmdir(destination_dir);
    if (case_path(self, source_dir, "regular.txt", separator, file, sizeof(file)))
        remove(file);
    if (case_path(self, source_dir, "skip.fifo", separator, file, sizeof(file)))
        remove(file);
    peer_rmdir(source_dir);
#endif
}

static void test_transfer_multi_root_and_parents(peer *self)
{
    char source_a[PEER_PATH_BYTES];
    char source_b[PEER_PATH_BYTES];
    char destination[PEER_PATH_BYTES];
    char missing[PEER_PATH_BYTES];
    char missing_parent[PEER_PATH_BYTES];
    char missing_child[PEER_PATH_BYTES];
    char created[PEER_PATH_BYTES];
    char created_parent[PEER_PATH_BYTES];
    char created_child[PEER_PATH_BYTES];
    char file[PEER_PATH_BYTES];
    char text[64];
    char error_code[64];
    char separator = self->environment.os2 ? '\\' : '/';
    const char *single[1];
    const char *sources[2];
    rex_wire_TransferComplete complete;
    rex_arena complete_arena;

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-multi-a.txt",
            separator,
            source_a,
            sizeof(source_a)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-multi-b.txt",
            separator,
            source_b,
            sizeof(source_b)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-multi-destination",
            separator,
            destination,
            sizeof(destination)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-missing-parent",
            separator,
            missing_parent,
            sizeof(missing_parent)
        )
        || !case_path(
            self,
            missing_parent,
            "child",
            separator,
            missing_child,
            sizeof(missing_child)
        )
        || !case_path(self, missing_child, "file.txt", separator, missing, sizeof(missing))
        || !case_path(
            self,
            self->request_workdir,
            "transfer-created-parent",
            separator,
            created_parent,
            sizeof(created_parent)
        )
        || !case_path(
            self,
            created_parent,
            "child",
            separator,
            created_child,
            sizeof(created_child)
        )
        || !case_path(self, created_child, "file.txt", separator, created, sizeof(created))) {
        return;
    }
    if (!peer_write_text(self, source_a, "a"))
        return;
    if (!peer_write_text(self, source_b, "b"))
        return;
    remove(missing);
    peer_rmdir(missing_child);
    peer_rmdir(missing_parent);
    single[0] = source_a;
    error_code[0] = '\0';
    CHECK_INT(
        self,
        "missing parent rejected",
        0,
        peer_transfer_full(
            self,
            single,
            1U,
            missing,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            0U,
            REX_FALSE,
            NULL,
            NULL,
            error_code,
            sizeof(error_code)
        )
    );
    CHECK_TEXT(self, "missing parent code", "transfer_parent_missing", error_code);

    remove(created);
    peer_rmdir(created_child);
    peer_rmdir(created_parent);
    CHECK_INT(
        self,
        "created parent accepted",
        1,
        peer_transfer_full(
            self,
            single,
            1U,
            created,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            0U,
            REX_TRUE,
            NULL,
            NULL,
            NULL,
            0U
        )
    );
    CHECK_INT(self, "created parent read", 1, peer_read_text(created, text, sizeof(text)));
    CHECK_TEXT(self, "created parent text", "a", text);
    remove(created);
    peer_rmdir(created_child);
    peer_rmdir(created_parent);

    if (case_path(self, destination, "transfer-multi-a.txt", separator, file, sizeof(file)))
        remove(file);
    if (case_path(self, destination, "transfer-multi-b.txt", separator, file, sizeof(file)))
        remove(file);
    peer_rmdir(destination);
    if (!case_mkdir(self, destination))
        return;
    sources[0] = source_a;
    sources[1] = source_b;
    rex_arena_init(&complete_arena);
    CHECK_INT(
        self,
        "multi-root accepted",
        1,
        peer_transfer_full(
            self,
            sources,
            2U,
            destination,
            REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            0U,
            REX_TRUE,
            &complete,
            &complete_arena,
            NULL,
            0U
        )
    );
    CHECK_INT(self, "multi-root files", 2, (long)complete.files);
    CHECK_INT(self, "multi-root committed", 2, (long)complete.committed_roots.count);
    CHECK_INT(
        self,
        "multi-root committed alignment",
        0,
        (rex_size)(void *)complete.committed_roots.items % 8U
    );
    if (case_path(self, destination, "transfer-multi-a.txt", separator, file, sizeof(file))) {
        CHECK_INT(self, "multi-root a read", 1, peer_read_text(file, text, sizeof(text)));
        CHECK_TEXT(self, "multi-root a text", "a", text);
        remove(file);
    }
    if (case_path(self, destination, "transfer-multi-b.txt", separator, file, sizeof(file))) {
        CHECK_INT(self, "multi-root b read", 1, peer_read_text(file, text, sizeof(text)));
        CHECK_TEXT(self, "multi-root b text", "b", text);
        remove(file);
    }
    rex_arena_reset(&complete_arena);
    peer_rmdir(destination);
    remove(source_a);
    remove(source_b);
}

static int peer_write_pattern(peer *self, const char *path, rex_size length);

static void test_transfer_direct_abort(peer *self)
{
    enum {
        DIRECT_ABORT_BYTES = 4U * 1024U * 1024U
    };
    char source[PEER_PATH_BYTES];
    char separator = self->environment.os2 ? '\\' : '/';
    rex_wire_ExportOpen export_open;
    rex_wire_Roots roots;
    rex_wire_TransferAccept accept;
    rex_str source_items[1];
    rex_str plan_items[1];
    rex_arena arena;
    rex_buf body;
    rex_message_kind kind = REX_MSG_ERROR;
    rex_u32 stream = 0U;
    rex_u32 exec_stream = 0U;
    char connection_id[PEER_MAX_ID];
    char session_id[PEER_MAX_ID];
    char error_code[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    const char *expected_output =
        self->environment.os2 ? "direct-transfer-recovered\r\n" : "direct-transfer-recovered";

    if (!self->direct) {
        case_skip(self, "direct mode only");
        return;
    }
    if (!case_path(
            self,
            self->request_workdir,
            "transfer-direct-abort.bin",
            separator,
            source,
            sizeof(source)
        )) {
        return;
    }
    remove(source);
    if (!peer_write_pattern(self, source, DIRECT_ABORT_BYTES))
        return;
    rex_arena_init(&arena);
    memset(&roots, 0, sizeof(roots));
    source_items[0] = str_of(source);
    memset(&export_open, 0, sizeof(export_open));
    export_open.transfer_id = str_of("peer-transfer");
    export_open.sources.items = source_items;
    export_open.sources.count = 1U;
    export_open.symlink_mode = REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE;
    export_open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    if (!peer_open_stream(self, &stream))
        goto done;
    rex_buf_init(&body);
    if (rex_wire_ExportOpen_write(&body, &export_open, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, stream, REX_MSG_EXPORT_OPEN, &body)) {
        FAIL(self, "cannot send direct abort ExportOpen");
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);
    rex_buf_init(&body);
    if (!peer_read(self, stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
        rex_buf_free(&body);
        goto done;
    }
    if (kind != REX_MSG_ROOTS) {
        if (kind == REX_MSG_ERROR)
            dump_wire_error(
                self,
                __FILE__,
                __LINE__,
                "direct abort export",
                view_of(body.data, body.len)
            );
        rex_buf_free(&body);
        goto done;
    }
    if (rex_wire_Roots_decode(
            view_of(body.data, body.len),
            &roots,
            &arena,
            self->protocol_minor,
            NULL
        )
        != REX_OK) {
        rex_buf_free(&body);
        FAIL(self, "cannot decode direct abort roots");
        goto done;
    }
    rex_buf_free(&body);
    memset(&accept, 0, sizeof(accept));
    plan_items[0] = ((rex_wire_Root *)roots.roots.items)[0].name;
    accept.destination_mode = REX_WIRE_TRANSFER_MODE_EXACT;
    accept.resolved_destination = str_of(source);
    accept.root_plan.items = plan_items;
    accept.root_plan.count = 1U;
    accept.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    rex_buf_init(&body);
    if (rex_wire_TransferAccept_write(&body, &accept, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, stream, REX_MSG_TRANSFER_ACCEPT, &body)) {
        FAIL(self, "cannot send direct abort accept");
        rex_buf_free(&body);
        goto done;
    }
    rex_buf_free(&body);
    for (;;) {
        rex_buf_init(&body);
        if (!peer_read(self, stream, &kind, &body, PEER_EXEC_TIMEOUT_MS)) {
            rex_buf_free(&body);
            goto done;
        }
        if (kind == REX_MSG_ERROR) {
            dump_wire_error(
                self,
                __FILE__,
                __LINE__,
                "direct abort relay",
                view_of(body.data, body.len)
            );
            rex_buf_free(&body);
            goto done;
        }
        if (kind == REX_MSG_RAW_DATA) {
            CHECK_INT(self, "direct abort saw data", 1, body.len != 0U);
            rex_buf_free(&body);
            break;
        }
        rex_buf_free(&body);
    }
    if (self->mux != NULL) {
        rex_yamux_destroy(self->mux);
        self->mux = NULL;
    }
    if (self->net != NULL) {
        rex_net_close(self->net);
        self->net = NULL;
    }
    reset_peer_streams(self);
    if (!reconnect_daemon(self, connection_id, sizeof(connection_id)))
        goto done;
    if (!open_exec(
            self,
            self->environment.os2 ? "echo direct-transfer-recovered"
                                  : "printf direct-transfer-recovered",
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        goto done;
    if (!send_takeover(self, exec_stream))
        goto done;
    rex_buf_init(&output);
    if (read_exec_result(self, exec_stream, &output, &terminal, error_code, sizeof(error_code))) {
        CHECK_INT(
            self,
            "direct transfer abort output length",
            (long)strlen(expected_output),
            (long)output.len
        );
        CHECK_INT(
            self,
            "direct transfer abort output",
            1,
            output.len == strlen(expected_output)
                && memcmp(output.data, expected_output, output.len) == 0
        );
        CHECK_EXIT(self, "direct transfer abort exit", &terminal, 0);
    }
    rex_buf_free(&output);

done:
    rex_arena_reset(&arena);
    remove(source);
}

static void test_transfer_file(peer *self)
{
    char source[PEER_PATH_BYTES];
    char destination[PEER_PATH_BYTES];
    char text[64];
    rex_wire_TransferComplete complete;

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-source.txt",
            self->environment.os2 ? '\\' : '/',
            source,
            sizeof(source)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-destination.txt",
            self->environment.os2 ? '\\' : '/',
            destination,
            sizeof(destination)
        ))
        return;
    remove(destination);
    if (!peer_write_text(self, source, "c89 peer transfer"))
        return;
    if (!peer_transfer(
            self,
            source,
            destination,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            &complete
        ))
        return;
    CHECK_INT(self, "transfer files", 1, (long)complete.files);
    CHECK_INT(self, "transfer bytes", 17, (long)complete.bytes);
    CHECK_INT(self, "transfer read text", 1, peer_read_text(destination, text, sizeof(text)));
    CHECK_TEXT(self, "transfer text", "c89 peer transfer", text);
    remove(source);
    remove(destination);
}

static void test_transfer_path_normalization(peer *self)
{
    char source[PEER_PATH_BYTES];
    char base[PEER_PATH_BYTES];
    char trailing[PEER_PATH_BYTES + 2U];
    char missing[PEER_PATH_BYTES];
    char error_code[PEER_MAX_ID];
    rex_wire_TransferComplete complete;
    char separator = self->environment.os2 ? '\\' : '/';
    const char *basename = "transfer-path-source.txt";

    if (!case_path(self, self->request_workdir, basename, separator, source, sizeof(source)))
        return;
    if (self->environment.os2) {
        snprintf(base, sizeof(base), "C:\\c89-peer-path-root");
    } else if (!case_path(
                   self,
                   self->request_workdir,
                   "c89-peer-path-root",
                   separator,
                   base,
                   sizeof(base)
               )) {
        return;
    }
    snprintf(trailing, sizeof(trailing), "%s%c", base, separator);
    if (!peer_write_text(self, source, "path"))
        return;
    peer_rmdir(base);

    if (!peer_transfer_file_into_directory(self, source, basename, base, "path"))
        goto done;
    peer_rmdir(base);
    if (!peer_transfer_file_into_directory(self, source, basename, trailing, "path"))
        goto done;
    peer_rmdir(base);

    if (!case_path(self, base, "missing", separator, missing, sizeof(missing))
        || !case_path(self, missing, "destination", separator, missing, sizeof(missing)))
        goto done;
    if (peer_transfer_path(
            self,
            source,
            missing,
            REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY,
            REX_FALSE,
            &complete,
            error_code,
            sizeof(error_code)
        ))
        FAIL(self, "missing transfer parent unexpectedly accepted");
    else
        CHECK_TEXT(self, "missing transfer parent code", "transfer_parent_missing", error_code);

done:
    remove(source);
}

static void test_transfer_directory_exclude(peer *self)
{
    char source[PEER_PATH_BYTES];
    char source_sub[PEER_PATH_BYTES];
    char destination[PEER_PATH_BYTES];
    char destination_sub[PEER_PATH_BYTES];
    char file[PEER_PATH_BYTES];
    char skip[PEER_PATH_BYTES];
    char text[64];
    rex_wire_TransferComplete complete;
    char separator = self->environment.os2 ? '\\' : '/';

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-source-dir",
            separator,
            source,
            sizeof(source)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-destination-dir",
            separator,
            destination,
            sizeof(destination)
        ))
        return;
    peer_rmdir(destination);
    peer_rmdir(source);
    remove(destination);
    if (!case_mkdir(self, source))
        return;
    if (!case_path(self, source, "sub", separator, source_sub, sizeof(source_sub))
        || !case_mkdir(self, source_sub))
        return;
    if (!case_path(self, source, "keep.txt", separator, file, sizeof(file))
        || !case_path(self, source_sub, "nested.txt", separator, source_sub, sizeof(source_sub))
        || !case_path(self, source, "skip.log", separator, skip, sizeof(skip)))
        return;
    if (!peer_write_text(self, file, "keep"))
        return;
    if (!peer_write_text(self, source_sub, "nested"))
        return;
    if (!peer_write_text(self, skip, "skip"))
        return;
    if (!peer_transfer(
            self,
            source,
            destination,
            REX_WIRE_TRANSFER_MODE_AUTO,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            "*.log",
            &complete
        ))
        return;
    CHECK_INT(self, "transfer directory files", 2, (long)complete.files);
    if (!case_path(self, destination, "keep.txt", separator, file, sizeof(file))
        || !peer_read_text(file, text, sizeof(text)))
        FAIL(self, "cannot read transferred keep file");
    else
        CHECK_TEXT(self, "transfer keep text", "keep", text);
    if (!case_path(self, destination, "sub", separator, destination_sub, sizeof(destination_sub))
        || !case_path(self, destination_sub, "nested.txt", separator, file, sizeof(file))
        || !peer_read_text(file, text, sizeof(text)))
        FAIL(self, "cannot read transferred nested file");
    else
        CHECK_TEXT(self, "transfer nested text", "nested", text);
    if (!case_path(self, destination, "skip.log", separator, skip, sizeof(skip)))
        return;
    {
        FILE *excluded = fopen(skip, "rb");

        CHECK_INT(self, "transfer excluded file absent", 0, excluded != NULL);
        if (excluded != NULL)
            fclose(excluded);
    }
    if (case_path(self, destination, "keep.txt", separator, file, sizeof(file)))
        remove(file);
    if (case_path(self, destination, "skip.log", separator, file, sizeof(file)))
        remove(file);
    if (case_path(self, destination, "sub", separator, destination_sub, sizeof(destination_sub))) {
        if (case_path(self, destination_sub, "nested.txt", separator, file, sizeof(file)))
            remove(file);
        peer_rmdir(destination_sub);
    }
    peer_rmdir(destination);
    if (!peer_transfer(
            self,
            source,
            destination,
            REX_WIRE_TRANSFER_MODE_AUTO,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            "sub/**",
            &complete
        ))
        return;
    CHECK_INT(self, "recursive exclude files", 2, (long)complete.files);
    if (!case_path(self, destination, "skip.log", separator, file, sizeof(file))
        || !peer_read_text(file, text, sizeof(text)))
        FAIL(self, "recursive exclude lost sibling file");
    else
        CHECK_TEXT(self, "recursive exclude sibling text", "skip", text);
    {
        rex_fs_meta meta;
        rex_fs_error error;
        rex_result result;

        result = rex_fs_stat(destination_sub, &meta, &error);
        CHECK_INT(self, "recursive exclude prunes directory", 0, result == REX_OK);
    }
    {
        char nested[PEER_PATH_BYTES];
        char sub[PEER_PATH_BYTES];

        if (case_path(self, destination, "keep.txt", separator, file, sizeof(file)))
            remove(file);
        if (case_path(self, destination, "skip.log", separator, file, sizeof(file)))
            remove(file);
        if (case_path(self, destination, "sub", separator, sub, sizeof(sub))) {
            if (case_path(self, sub, "nested.txt", separator, nested, sizeof(nested)))
                remove(nested);
            peer_rmdir(sub);
        }
        peer_rmdir(destination);
        if (case_path(self, source, "keep.txt", separator, file, sizeof(file)))
            remove(file);
        if (case_path(self, source, "skip.log", separator, file, sizeof(file)))
            remove(file);
        if (case_path(self, source, "sub", separator, sub, sizeof(sub))) {
            if (case_path(self, sub, "nested.txt", separator, nested, sizeof(nested)))
                remove(nested);
            peer_rmdir(sub);
        }
        peer_rmdir(source);
    }
}

static int peer_write_pattern(peer *self, const char *path, rex_size length)
{
    static const char pattern[] = "0123456789abcdef";
    FILE *file = fopen(path, "wb");
    rex_size written = 0U;

    if (file == NULL) {
        case_setup_fail(self, "cannot open pattern fixture");
        return 0;
    }
    while (written < length) {
        char buffer[4096];
        rex_size chunk = length - written;
        rex_size index;

        if (chunk > sizeof(buffer))
            chunk = sizeof(buffer);
        for (index = 0U; index < chunk; ++index)
            buffer[index] = pattern[(written + index) % 16U];
        if (fwrite(buffer, 1U, chunk, file) != chunk) {
            fclose(file);
            case_setup_fail(self, "cannot write pattern fixture");
            return 0;
        }
        written += chunk;
    }
    if (fclose(file) != 0) {
        case_setup_fail(self, "cannot close pattern fixture");
        return 0;
    }
    return 1;
}

static int peer_check_pattern_file(const char *path, rex_size length)
{
    static const char pattern[] = "0123456789abcdef";
    FILE *file = fopen(path, "rb");
    rex_size offset = 0U;
    int ok = 1;

    if (file == NULL)
        return 0;
    while (offset < length) {
        char buffer[4096];
        rex_size chunk = length - offset;
        rex_size index;

        if (chunk > sizeof(buffer))
            chunk = sizeof(buffer);
        if (fread(buffer, 1U, chunk, file) != chunk) {
            ok = 0;
            break;
        }
        for (index = 0U; index < chunk; ++index) {
            if (buffer[index] != pattern[(offset + index) % 16U]) {
                ok = 0;
                break;
            }
        }
        if (!ok)
            break;
        offset += chunk;
    }
    if (ok && fgetc(file) != EOF)
        ok = 0;
    fclose(file);
    return ok;
}

static void test_transfer_large_file(peer *self)
{
    enum {
        TRANSFER_LARGE = 300000U
    };
    char source[PEER_PATH_BYTES];
    char destination[PEER_PATH_BYTES];
    rex_wire_TransferComplete complete;
    char separator = self->environment.os2 ? '\\' : '/';

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-large-source.bin",
            separator,
            source,
            sizeof(source)
        )
        || !case_path(
            self,
            self->request_workdir,
            "transfer-large-destination.bin",
            separator,
            destination,
            sizeof(destination)
        ))
        return;
    remove(destination);
    if (!peer_write_pattern(self, source, TRANSFER_LARGE))
        return;
    if (!peer_transfer(
            self,
            source,
            destination,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            &complete
        ))
        return;
    CHECK_INT(self, "transfer large bytes", TRANSFER_LARGE, (long)complete.bytes);
    CHECK_INT(
        self,
        "transfer large content",
        1,
        peer_check_pattern_file(destination, TRANSFER_LARGE)
    );
    remove(source);
    remove(destination);
}

static void test_transfer_nested_large(peer *self)
{
    enum {
        NESTED_LARGE = 1024U * 1024U
    };
    char source_dir[PEER_PATH_BYTES];
    char source_sub[PEER_PATH_BYTES];
    char source_file[PEER_PATH_BYTES];
    char destination_dir[PEER_PATH_BYTES];
    char destination_sub[PEER_PATH_BYTES];
    char destination_file[PEER_PATH_BYTES];
    rex_wire_TransferComplete complete;
    char separator = self->environment.os2 ? '\\' : '/';

    if (!case_path(
            self,
            self->request_workdir,
            "transfer-nested-source",
            separator,
            source_dir,
            sizeof(source_dir)
        )
        || !case_path(self, source_dir, "sub", separator, source_sub, sizeof(source_sub))
        || !case_path(self, source_sub, "large.bin", separator, source_file, sizeof(source_file))
        || !case_path(
            self,
            self->request_workdir,
            "transfer-nested-destination",
            separator,
            destination_dir,
            sizeof(destination_dir)
        )
        || !case_path(
            self,
            destination_dir,
            "sub",
            separator,
            destination_sub,
            sizeof(destination_sub)
        )
        || !case_path(
            self,
            destination_sub,
            "large.bin",
            separator,
            destination_file,
            sizeof(destination_file)
        )) {
        return;
    }
    remove(source_file);
    remove(destination_file);
    peer_rmdir(source_sub);
    peer_rmdir(source_dir);
    peer_rmdir(destination_sub);
    peer_rmdir(destination_dir);
    if (!case_mkdir(self, source_dir) || !case_mkdir(self, source_sub)) {
        return;
    }
    if (!peer_write_pattern(self, source_file, NESTED_LARGE))
        return;
    if (!peer_transfer(
            self,
            source_dir,
            destination_dir,
            REX_WIRE_TRANSFER_MODE_EXACT,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE,
            NULL,
            &complete
        ))
        return;
    CHECK_INT(self, "transfer nested large files", 1, (long)complete.files);
    CHECK_INT(self, "transfer nested large bytes", NESTED_LARGE, (long)complete.bytes);
    CHECK_INT(
        self,
        "transfer nested large content",
        1,
        peer_check_pattern_file(destination_file, NESTED_LARGE)
    );
    remove(source_file);
    remove(destination_file);
    peer_rmdir(source_sub);
    peer_rmdir(source_dir);
    peer_rmdir(destination_sub);
    peer_rmdir(destination_dir);
}

static void test_transfer_relative_rejected(peer *self)
{
    rex_wire_ExportOpen open;
    rex_str source_items[1];
    rex_buf body;
    rex_u32 stream = 0U;
    char code[PEER_MAX_ID];

    source_items[0] = str_of("relative-transfer.txt");
    memset(&open, 0, sizeof(open));
    open.transfer_id = str_of("peer-transfer");
    open.sources.items = source_items;
    open.sources.count = 1U;
    open.symlink_mode = REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE;
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    if (!peer_open_stream(self, &stream))
        return;
    rex_buf_init(&body);
    if (rex_wire_ExportOpen_write(&body, &open, self->protocol_minor, NULL) != REX_OK
        || !peer_send(self, stream, REX_MSG_EXPORT_OPEN, &body)) {
        rex_buf_free(&body);
        return;
    }
    rex_buf_free(&body);
    if (read_error_code(self, stream, code, sizeof(code)))
        CHECK_TEXT(self, "transfer relative error", "transfer_path_not_absolute", code);
    read_stream_close(self, stream, PEER_EXEC_TIMEOUT_MS);
}

static int emit_bytes(int count)
{
    static const char pattern[] = "0123456789abcdef";
    char buffer[4096];
    unsigned index;
    int written = 0;

    for (index = 0U; index < sizeof(buffer); ++index)
        buffer[index] = pattern[index % 16U];
    while (written < count) {
        int chunk = count - written;

        if (chunk > (int)sizeof(buffer))
            chunk = (int)sizeof(buffer);
        if (fwrite(buffer, 1U, (size_t)chunk, stdout) != (size_t)chunk)
            return 1;
        written += chunk;
    }
    fflush(stdout);
    return 0;
}

static int emit_raw_bytes(const char *hex)
{
    unsigned pass;
    unsigned value;

    if (hex != NULL) {
        unsigned char bytes[8];
        size_t length = strlen(hex);
        size_t index;

        if (length == 0U || (length & 1U) != 0U || length > sizeof(bytes) * 2U)
            return 1;
        for (index = 0U; index < length; index += 2U) {
            char pair[3];
            char *end;

            memcpy(pair, hex + index, 2U);
            pair[2] = '\0';
            value = (unsigned)strtoul(pair, &end, 16);
            if (end != pair + 2U || value > 255U)
                return 1;
            bytes[index / 2U] = (unsigned char)value;
        }
        for (pass = 0U; pass < 64U; ++pass) {
            if (fwrite(bytes, 1U, length / 2U, stdout) != length / 2U)
                return 1;
        }
        return fflush(stdout) == 0 ? 0 : 1;
    }
    fputs("c89-raw-start\n", stdout);
    for (pass = 0U; pass < 4U; ++pass) {
        for (value = 0x80U; value <= 0xFFU; ++value) {
            if (fputc((int)value, stdout) == EOF)
                return 1;
        }
    }
    fputs("\nc89-raw-end\n", stdout);
    fflush(stdout);
    return 0;
}

static int emit_locale(void)
{
    static const char *const names[] = {"LANG", "LC_CTYPE", "LC_ALL"};
    unsigned index;

    for (index = 0U; index < REX_ARRAY_SIZE(names); ++index) {
        const char *value = getenv(names[index]);

        if (printf("%s=%s\n", names[index], value != NULL ? value : "<unset>") < 0)
            return 1;
    }
    return fflush(stdout) == 0 ? 0 : 1;
}

static void test_spawn_watchdog(peer *self)
{
#if defined(REX_PLATFORM_OS2) && defined(REX_OS2_TEST)
    rex_spawn_req request;
    rex_proc *proc = (rex_proc *)1;
    rex_source *source = NULL;
    rex_error error;
    rex_result result;

    memset(&request, 0, sizeof(request));
    request.shell = self->environment.shell;
    request.command = "exit 0";
    request.workdir = self->config_workdir;
    request.spawn_timeout_ms = 1000U;
    rex_error_clear(&error);
    result = rex_source_open(&source, self->loop, 0U, 4096U, &error);
    if (!CHECK_INT(self, "watchdog source", REX_OK, result))
        return;
    request.source = source;
    rex_spawn_test_fail_watchdog(1);
    result = rex_spawn(self->spawner, &self->blocks, &request, 0U, &proc, &error);
    rex_spawn_test_fail_watchdog(0);
    (void)CHECK_INT(self, "watchdog failure result", REX_ERR_IO, result);
    (void)CHECK_INT(self, "watchdog failure output", 1, proc == NULL);
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(source);
#else
    case_skip(self, "OS/2 spawn test hook required");
#endif
}

#if defined(REX_PLATFORM_OS2) && defined(REX_OS2_TEST)
static void reuse_tid_thread(void *argument)
{
    REX_UNUSED(argument);
    DosSleep(1500U);
    _endthread();
}
#endif

static void test_release_after_worker_exit(peer *self)
{
#if defined(REX_PLATFORM_OS2) && defined(REX_OS2_TEST)
    rex_error error;
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_event event;
    rex_time start;
    rex_u64 elapsed;
    int tid;
    int exited = 0;
    unsigned index;
    rex_result result;

    rex_error_clear(&error);
    result = rex_block_pool_init(&pool, 4096U, 8U, &error);
    (void)CHECK_INT(self, "reuse pool", REX_OK, result);
    if (result != REX_OK)
        return;
    result = rex_loop_open(&loop, &error);
    (void)CHECK_INT(self, "reuse port", REX_OK, result);
    if (result != REX_OK) {
        rex_block_pool_free(&pool);
        return;
    }
    result = rex_spawner_open(&spawner, &error);
    (void)CHECK_INT(self, "reuse spawner", REX_OK, result);
    if (result != REX_OK) {
        rex_loop_close(loop);
        rex_block_pool_free(&pool);
        return;
    }
    rex_loop_set_reaper(loop, rex_spawner_reap, spawner);
    memset(&request, 0, sizeof(request));
    request.shell = self->environment.shell;
    request.command = "exit 0";
    request.workdir = self->config_workdir;
    request.spawn_timeout_ms = 5000U;
    result = rex_source_open(&source, loop, 1U, 4096U, &error);
    if (result == REX_OK) {
        request.source = source;
        result = rex_spawn(spawner, &pool, &request, 1U, &proc, &error);
    }
    (void)CHECK_INT(self, "reuse spawn", REX_OK, result);
    if (result != REX_OK) {
        rex_source_release(source);
        rex_spawner_close(spawner);
        rex_loop_close(loop);
        rex_block_pool_free(&pool);
        return;
    }
    for (index = 0U; index < 100U && !exited; ++index) {
        (void)peer_loop_wait(self, loop, &event, 100U);
        (void)rex_source_read(source, 0U, NULL, 0U, &view);
        exited = view.process == REX_PROCESS_EXITED;
    }
    (void)CHECK_INT(self, "reuse exit", 1, exited);
    if (!exited) {
        rex_proc_release(proc);
        rex_source_release(source);
        rex_spawner_close(spawner);
        rex_loop_close(loop);
        rex_block_pool_free(&pool);
        return;
    }
    DosSleep(20U);
    tid = _beginthread(reuse_tid_thread, NULL, 64U * 1024U, NULL);
    (void)CHECK_INT(self, "reuse thread", 1, tid != -1);
    start = rex_time_now();
    rex_proc_release(proc);
    elapsed = elapsed_ms(start, rex_time_now());
    (void)CHECK_INT(self, "release after worker exit under 700ms", 1, elapsed < 700U);
    rex_source_release(source);
    rex_spawner_close(spawner);
    rex_loop_close(loop);
    rex_block_pool_free(&pool);
#else
    case_skip(self, "OS/2 worker lifecycle test hook required");
#endif
}

static void test_release_running_child(peer *self)
{
#if defined(REX_PLATFORM_OS2) && defined(REX_OS2_TEST)
    rex_error error;
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    rex_time start;
    rex_u64 elapsed;
    rex_result result;

    rex_error_clear(&error);
    result = rex_block_pool_init(&pool, 4096U, 8U, &error);
    (void)CHECK_INT(self, "running child pool", REX_OK, result);
    if (result != REX_OK)
        return;
    result = rex_loop_open(&loop, &error);
    (void)CHECK_INT(self, "running child port", REX_OK, result);
    if (result != REX_OK) {
        rex_block_pool_free(&pool);
        return;
    }
    result = rex_spawner_open(&spawner, &error);
    (void)CHECK_INT(self, "running child spawner", REX_OK, result);
    if (result != REX_OK) {
        rex_loop_close(loop);
        rex_block_pool_free(&pool);
        return;
    }
    rex_loop_set_reaper(loop, rex_spawner_reap, spawner);
    memset(&request, 0, sizeof(request));
    request.shell = self->environment.shell;
    request.command = "ping -n 5 127.0.0.1 >nul";
    request.workdir = self->config_workdir;
    request.spawn_timeout_ms = 5000U;
    result = rex_source_open(&source, loop, 1U, 4096U, &error);
    if (result == REX_OK) {
        request.source = source;
        result = rex_spawn(spawner, &pool, &request, 1U, &proc, &error);
    }
    (void)CHECK_INT(self, "running child spawn", REX_OK, result);
    if (result != REX_OK) {
        rex_source_release(source);
        rex_spawner_close(spawner);
        rex_loop_close(loop);
        rex_block_pool_free(&pool);
        return;
    }
    DosSleep(200U);
    start = rex_time_now();
    rex_proc_release(proc);
    elapsed = elapsed_ms(start, rex_time_now());
    (void)CHECK_INT(self, "release running child under 1000ms", 1, elapsed < 1000U);
    rex_source_release(source);
    rex_spawner_close(spawner);
    rex_loop_close(loop);
    rex_block_pool_free(&pool);
#else
    case_skip(self, "OS/2 worker lifecycle test hook required");
#endif
}

static void test_committed_release(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    rex_u64 offset;

    if (!open_exec(self, "echo c89-committed", &exec_stream, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, exec_stream, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    rex_buf_free(&output);
    offset = terminal.final_offset;
    if (!exec_stop(self, session_id))
        return;
    (void)exec_release_committed_error(self, session_id, offset + 1U, "bad_request");
    (void)exec_release_committed(self, session_id, offset);
    (void)exec_release_committed(self, session_id, offset);
}

static void test_committed_before_terminal(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    (void)exec_release_committed_error(self, session_id, 0U, "bad_request");
    if (exec_stop(self, session_id)) {
        rex_buf output;
        rex_wire_SourceTerminal terminal;
        char error_code[PEER_MAX_ID];

        rex_buf_init(&output);
        (
            void
        )read_exec_result(self, exec_stream, &output, &terminal, error_code, sizeof(error_code));
        rex_buf_free(&output);
    }
    exec_release(self, session_id);
}

static void test_abandon_unknown(peer *self)
{
    (void)exec_release(self, "c89s0000000000000000");
}

static void test_abandon_live(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!exec_release(self, session_id))
        return;
    (void)exec_stop_unknown(self, session_id);
    (void)exec_release(self, session_id);
}

static void test_abandon_live_reuse(peer *self)
{
    unsigned iteration;

    /* Exceed max_open_sessions so a retained abandoned session is visible. */
    for (iteration = 0U; iteration < 9U; ++iteration) {
        rex_u32 exec_stream = 0U;
        char session_id[PEER_MAX_ID];

        if (!open_exec(
                self,
                self->environment.long_command,
                &exec_stream,
                session_id,
                sizeof(session_id)
            ))
            return;
        if (!send_takeover(self, exec_stream))
            return;
        if (!exec_release(self, session_id))
            return;
    }
}

static void test_abandon_terminal(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (!open_exec(self, "echo c89-abandon", &exec_stream, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, exec_stream, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    rex_buf_free(&output);
    (void)exec_release(self, session_id);
    (void)exec_release(self, session_id);
}

static void test_abandon_output_holder(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];
    rex_time started;
    rex_u64 elapsed;

    if (self->environment.os2)
        return;
    if (!open_exec(self, "sleep 2 & echo c89-holder", &exec_stream, session_id, sizeof(session_id)))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    started = now_time(self);
    if (!exec_release(self, session_id))
        return;
    elapsed = elapsed_ms(started, now_time(self));
    CHECK_INT(self, "abandon holder elapsed under 1000ms", 1, elapsed < 1000U);
    (void)exec_stop_unknown(self, session_id);
}

static void test_output_drain_tail(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];

    if (self->environment.os2)
        return;
    if (!open_exec(
            self,
            "(sleep 1; printf c89-late) & printf c89-early",
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    rex_buf_init(&output);
    if (!read_exec_result(self, exec_stream, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    CHECK_CONTAINS(self, "drain tail early", &output, "c89-early");
    CHECK_CONTAINS(self, "drain tail late", &output, "c89-late");
    rex_buf_free(&output);
    (void)exec_release(self, session_id);
}

static void test_output_drain_bound(peer *self)
{
    rex_u32 exec_stream = 0U;
    char session_id[PEER_MAX_ID];
    rex_buf output;
    rex_wire_SourceTerminal terminal;
    char error_code[PEER_MAX_ID];
    rex_time started;
    rex_u64 elapsed;

    if (self->environment.os2)
        return;
    if (!open_exec(
            self,
            "(sleep 5; printf c89-too-late) & printf c89-early",
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    started = now_time(self);
    rex_buf_init(&output);
    if (!read_exec_result(self, exec_stream, &output, &terminal, error_code, sizeof(error_code))) {
        rex_buf_free(&output);
        return;
    }
    elapsed = elapsed_ms(started, now_time(self));
    CHECK_CONTAINS(self, "drain bound early", &output, "c89-early");
    CHECK_EXCLUDES(self, "drain bound late", &output, "c89-too-late");
    CHECK_INT(self, "drain bound waited", 1, elapsed >= 2500U);
    CHECK_INT(self, "drain bound finished", 1, elapsed < 4500U);
    rex_buf_free(&output);
    (void)exec_release(self, session_id);
}

static void test_abandon_duplicate(peer *self)
{
    rex_u32 exec_stream = 0U;
    rex_u32 first = 0U;
    rex_u32 second = 0U;
    char session_id[PEER_MAX_ID];

    if (!open_exec(
            self,
            self->environment.long_command,
            &exec_stream,
            session_id,
            sizeof(session_id)
        ))
        return;
    if (!send_takeover(self, exec_stream))
        return;
    if (!exec_abandon_open(self, session_id, &first))
        return;
    /* Ending request input must preserve a release that is still waiting
       for source cleanup, as well as an already queued reply. */
    if (!peer_finish(self, first))
        return;
    if (!exec_abandon_open(self, session_id, &second))
        return;
    (void)read_released(self, first, session_id);
    (void)read_released(self, second, session_id);
    (void)exec_stop_unknown(self, session_id);
}

static int native_capture_state(peer *self, const rex_source_view *view, int *eof, int *exited)
{
    if (view->capture == REX_CAPTURE_FAILED || view->capture == REX_CAPTURE_CANCELLED
        || view->process == REX_PROCESS_WAIT_FAILED) {
        FAIL(self, "native source capture or wait failed");
        return 0;
    }
    *eof = view->capture == REX_CAPTURE_EOF;
    if (view->process == REX_PROCESS_EXITED && !*exited) {
        *exited = 1;
        return CHECK_INT(self, "native capture child exit", 0, view->exit_code)
               && CHECK_INT(self, "native capture child signal", 0, view->exit_signal);
    }
    return 1;
}

static void test_native_capture_window(peer *self)
{
    static const rex_u32 windows[] = {31U, 4097U, 262144U};
    unsigned test;

    for (test = 0U; test < REX_ARRAY_SIZE(windows); ++test) {
        rex_loop *loop = NULL;
        rex_spawner *spawner = NULL;
        rex_block_pool pool;
        rex_spawn_req request;
        rex_proc *proc = NULL;
        rex_source *source = NULL;
        rex_source_view view;
        rex_event event;
        rex_error error;
        rex_result result;
        rex_time deadline;
        rex_u64 received = 0U;
        rex_u32 window = windows[test];
        rex_u32 total = window * 2U + 17U;
        char command[PEER_PATH_BYTES * 2U];
        char scratch[4096];
        int eof = 0;
        int exited = 0;
        int valid = 1;
        int first_window = 1;

        if (rex_loop_open(&loop, &error) != REX_OK) {
            FAIL(self, "capture window port");
            return;
        }
        if (rex_spawner_open(&spawner, &error) != REX_OK) {
            FAIL(self, "capture window spawner");
            rex_loop_close(loop);
            return;
        }
        rex_loop_set_reaper(loop, rex_spawner_reap, spawner);
        if (rex_block_pool_init(&pool, 16384U, 32U, &error) != REX_OK) {
            FAIL(self, "capture window pool");
            rex_spawner_close(spawner);
            rex_loop_close(loop);
            return;
        }
        snprintf(
            command,
            sizeof(command),
            "%s --bytes %lu",
            self->environment.self_command,
            (unsigned long)total
        );
        memset(&request, 0, sizeof(request));
        request.shell = self->environment.shell;
        request.command = command;
        request.spawn_timeout_ms = 5000U;
        result = rex_source_open(&source, loop, 1U, window, &error);
        if (result == REX_OK) {
            request.source = source;
            result = rex_spawn(spawner, &pool, &request, 1U, &proc, &error);
        }
        if (result != REX_OK) {
            FAIL(self, "capture window spawn");
            rex_source_release(source);
            rex_spawner_close(spawner);
            rex_loop_close(loop);
            rex_block_pool_free(&pool);
            return;
        }
        deadline = after_ms(rex_time_now(), 5000U);
        while (rex_time_before(rex_time_now(), deadline) && valid) {
            rex_size copied = rex_source_read(source, received, scratch, sizeof(scratch), &view);
            rex_size index;
            static const char pattern[] = "0123456789abcdef";

            valid = native_capture_state(self, &view, &eof, &exited);
            for (index = 0U; index < copied; ++index) {
                if (scratch[index] != pattern[(received + index) % 16U])
                    valid = 0;
            }
            received += copied;
            if (first_window) {
                valid = CHECK_INT(self, "capture stays in window", 1, received <= window) && valid;
                if (received == window) {
                    rex_time blocked_until = after_ms(rex_time_now(), 50U);

                    /* Reading and resubmitting an old cursor cannot return
                       space. Only the later submission of received can. */
                    (void)rex_source_submit(source, 0U);
                    while (rex_time_before(rex_time_now(), blocked_until) && valid) {
                        (void)peer_loop_wait(self, loop, &event, 5U);
                        (void)rex_source_read(source, received, NULL, 0U, &view);
                        valid = native_capture_state(self, &view, &eof, &exited);
                        if (view.next_offset != received || eof) {
                            FAIL(self, "capture advanced beyond its unsubmitted window");
                            valid = 0;
                        }
                    }
                    first_window = 0;
                    (void)rex_source_submit(source, received);
                }
            } else if (copied != 0U) {
                (void)rex_source_submit(source, received);
            }
            if (eof && exited && received == view.next_offset)
                break;
            if (copied == 0U)
                (void)peer_loop_wait(self, loop, &event, 20U);
        }
        (void)CHECK_INT(self, "capture window exact bytes", total, (long)received);
        (void)CHECK_INT(self, "capture window output pattern", 1, valid);
        (void)CHECK_INT(self, "capture window EOF", 1, eof);
        (void)CHECK_INT(self, "capture window EXIT", 1, exited);
        rex_proc_release(proc);
        rex_source_release(source);
        rex_spawner_close(spawner);
        rex_loop_close(loop);
        rex_block_pool_free(&pool);
    }
}

static void test_native_capture_encoding_window(peer *self)
{
#if defined(REX_PLATFORM_OS2)
    static const char *const candidates[] = {"\xe4\xb8\xad", "\xd0\xaf", "\xce\xa9", "\xc3\xa9"};
    rex_u32 window = 17U;
    rex_encoding *encoding = NULL;
    char *converted = NULL;
    const char *probe = NULL;
    char hex[17];
    rex_buf raw;
    rex_buf carry;
    rex_buf expected;
    rex_buf output;
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    char scratch[4096];
    rex_event event;
    rex_error error;
    rex_result result;
    rex_time deadline;
    rex_size ceiling;
    rex_size converted_len = 0U;
    unsigned pass;
    unsigned index;
    unsigned blocked_windows = 0U;
    rex_bool fallback = REX_FALSE;
    int pool_ready = 0;
    int eof = 0;
    int exited = 0;
    int valid = 1;
    char command[PEER_PATH_BYTES * 2U];

    rex_buf_init(&raw);
    rex_buf_init(&carry);
    rex_buf_init(&expected);
    rex_buf_init(&output);
    /* Arbitrary high bytes can select different fallback codepages for
       different read boundaries. Use valid primary-codepage input so the
       reference checks capture credit without depending on that heuristic. */
    for (index = 0U; index < REX_ARRAY_SIZE(candidates); ++index) {
        result = rex_encoding_input(candidates[index], &converted, &error);
        if (result == REX_OK) {
            converted_len = strlen(converted);
            if (converted_len != 0U && converted_len <= 8U
                && converted_len < strlen(candidates[index])) {
                probe = candidates[index];
                break;
            }
        }
        free(converted);
        converted = NULL;
    }
    if (probe == NULL) {
        case_skip(self, "no expanding codepage probe");
        goto done;
    }
    /* write_text only commits complete UTF-8 characters, so keep the capture
       window on a character boundary and let it fill exactly. */
    window = (rex_u32)strlen(probe) * 6U;
    ceiling = window;
    for (index = 0U; index < converted_len; ++index)
        snprintf(
            hex + index * 2U,
            sizeof(hex) - index * 2U,
            "%02x",
            (unsigned)(unsigned char)converted[index]
        );
    result = REX_OK;
    for (pass = 0U; pass < 64U && result == REX_OK; ++pass)
        result = rex_buf_append(&raw, converted, converted_len, &error);
    if (result == REX_OK)
        result = rex_encoding_create(&encoding, &error);
    if (result == REX_OK) {
        result = rex_encoding_output(
            encoding,
            raw.data,
            raw.len,
            &carry,
            &expected,
            REX_TRUE,
            &fallback,
            &error
        );
    }
    if (!CHECK_INT(self, "capture encoding reference", REX_OK, result))
        goto done;
    if (!CHECK_INT(self, "capture reference uses primary codepage", 0, fallback)
        || !CHECK_INT(self, "capture reference expands", 1, expected.len > raw.len)
        || !CHECK_INT(
            self,
            "capture reference probe size",
            64U * (long)strlen(probe),
            (long)expected.len
        ))
        goto done;
    for (pass = 0U; pass < 64U; ++pass) {
        if (memcmp(expected.data + pass * strlen(probe), probe, strlen(probe)) != 0)
            valid = 0;
    }
    if (!CHECK_INT(self, "capture reference probe bytes", 1, valid))
        goto done;
    if (rex_loop_open(&loop, &error) != REX_OK) {
        FAIL(self, "capture encoding port");
        goto done;
    }
    if (rex_spawner_open(&spawner, &error) != REX_OK) {
        FAIL(self, "capture encoding spawner");
        goto done;
    }
    rex_loop_set_reaper(loop, rex_spawner_reap, spawner);
    if (rex_block_pool_init(&pool, 16384U, 8U, &error) != REX_OK) {
        FAIL(self, "capture encoding pool");
        goto done;
    }
    pool_ready = 1;
    snprintf(command, sizeof(command), "%s --raw-bytes %s", self->environment.self_command, hex);
    memset(&request, 0, sizeof(request));
    request.shell = self->environment.shell;
    request.command = command;
    request.spawn_timeout_ms = 5000U;
    result = rex_source_open(&source, loop, 1U, window, &error);
    if (result == REX_OK) {
        request.source = source;
        result = rex_spawn(spawner, &pool, &request, 1U, &proc, &error);
    }
    if (result != REX_OK) {
        failf_at(
            self,
            __FILE__,
            __LINE__,
            "capture encoding spawn failed: %s (%s)",
            error.message,
            rex_result_name(error.code)
        );
        goto done;
    }
    deadline = after_ms(rex_time_now(), 5000U);
    while (rex_time_before(rex_time_now(), deadline) && valid) {
        rex_size length = rex_source_read(source, output.len, scratch, sizeof(scratch), &view);

        valid = native_capture_state(self, &view, &eof, &exited);
        if (length != 0U) {
            valid = CHECK_INT(
                        self,
                        "encoded capture stays in byte window",
                        1,
                        output.len <= ceiling && length <= ceiling - output.len
                    )
                    && valid;
            if (rex_buf_append(&output, scratch, length, &error) != REX_OK) {
                FAIL(self, "capture encoding output allocation");
                valid = 0;
            }
            if (valid && output.len == ceiling && output.len < expected.len) {
                if (blocked_windows < 3U) {
                    rex_time blocked_until = after_ms(rex_time_now(), 20U);

                    (void)rex_source_submit(source, output.len - window);
                    while (rex_time_before(rex_time_now(), blocked_until) && valid) {
                        (void)peer_loop_wait(self, loop, &event, 5U);
                        (void)rex_source_read(source, output.len, NULL, 0U, &view);
                        valid = native_capture_state(self, &view, &eof, &exited);
                        if (view.next_offset != output.len || eof) {
                            FAIL(self, "encoded capture advanced beyond unsubmitted bytes");
                            valid = 0;
                        }
                    }
                    ++blocked_windows;
                }
                if (valid) {
                    (void)rex_source_submit(source, output.len);
                    ceiling = output.len + window;
                }
            }
        }
        if (eof && exited && output.len == view.next_offset)
            break;
        if (length == 0U)
            (void)peer_loop_wait(self, loop, &event, 20U);
    }
    (void)CHECK_INT(self, "encoded capture checked exhausted windows", 3, blocked_windows);
    (void)CHECK_INT(self, "encoded capture exact size", (long)expected.len, (long)output.len);
    (void)CHECK_INT(
        self,
        "encoded capture exact bytes",
        1,
        output.len == expected.len && memcmp(output.data, expected.data, expected.len) == 0
    );
    (void)CHECK_INT(self, "encoded capture EOF", 1, eof);
    (void)CHECK_INT(self, "encoded capture EXIT", 1, exited);

done:
    if (proc != NULL)
        rex_proc_release(proc);
    rex_source_release(source);
    if (spawner != NULL)
        rex_spawner_close(spawner);
    if (loop != NULL)
        rex_loop_close(loop);
    if (pool_ready)
        rex_block_pool_free(&pool);
    rex_encoding_destroy(encoding);
    free(converted);
    rex_buf_free(&raw);
    rex_buf_free(&carry);
    rex_buf_free(&expected);
    rex_buf_free(&output);
#else
    case_skip(self, "OS/2 only");
#endif
}

static void test_native_capture_release_exhausted(peer *self)
{
    unsigned test;
    unsigned count = self->environment.os2 ? 2U : 1U;

    for (test = 0U; test < count; ++test) {
        rex_loop *loop = NULL;
        rex_spawner *spawner = NULL;
        rex_block_pool pool;
        rex_spawn_req request;
        rex_proc *proc = NULL;
        rex_source *source = NULL;
        rex_source_view view;
        rex_event event;
        rex_error error;
        rex_result result;
        rex_time deadline;
        rex_time started;
        rex_size received = 0U;
        rex_u32 window = test == 0U ? 31U : 17U;
        char scratch[64];
        int valid = 1;
        char command[PEER_PATH_BYTES * 2U];

        if (rex_loop_open(&loop, &error) != REX_OK) {
            FAIL(self, "exhausted capture release port");
            return;
        }
        if (rex_spawner_open(&spawner, &error) != REX_OK) {
            FAIL(self, "exhausted capture release spawner");
            rex_loop_close(loop);
            return;
        }
        rex_loop_set_reaper(loop, rex_spawner_reap, spawner);
        if (rex_block_pool_init(&pool, 16384U, 8U, &error) != REX_OK) {
            FAIL(self, "exhausted capture release pool");
            rex_spawner_close(spawner);
            rex_loop_close(loop);
            return;
        }
        snprintf(
            command,
            sizeof(command),
            "%s %s",
            self->environment.self_command,
            test == 0U ? "--bytes 1048576" : "--raw-bytes"
        );
        memset(&request, 0, sizeof(request));
        request.shell = self->environment.shell;
        request.command = command;
        request.spawn_timeout_ms = 5000U;
        result = rex_source_open(&source, loop, 1U, window, &error);
        if (result == REX_OK) {
            request.source = source;
            result = rex_spawn(spawner, &pool, &request, 1U, &proc, &error);
        }
        if (result != REX_OK) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "exhausted capture release spawn failed: %s (%s)",
                error.message,
                rex_result_name(error.code)
            );
            rex_source_release(source);
            rex_spawner_close(spawner);
            rex_loop_close(loop);
            rex_block_pool_free(&pool);
            return;
        }
        deadline = after_ms(rex_time_now(), 5000U);
        while (rex_time_before(rex_time_now(), deadline) && received < window && valid) {
            rex_size copied = rex_source_read(source, received, scratch, sizeof(scratch), &view);

            received += copied;
            if (view.capture != REX_CAPTURE_OPEN || view.process == REX_PROCESS_WAIT_FAILED) {
                FAIL(self, "capture ended before release window was exhausted");
                valid = 0;
            }
            if (copied == 0U)
                (void)peer_loop_wait(self, loop, &event, 20U);
        }
        (void)CHECK_INT(self, "release capture exhausted exact credit", window, (long)received);
        deadline = after_ms(rex_time_now(), 50U);
        while (rex_time_before(rex_time_now(), deadline) && valid) {
            (void)peer_loop_wait(self, loop, &event, 5U);
            (void)rex_source_read(source, received, NULL, 0U, &view);
            if (view.next_offset != received || view.capture != REX_CAPTURE_OPEN) {
                FAIL(self, "release capture advanced while credit was exhausted");
                valid = 0;
            }
        }
        /* No submit: release must stop a reader waiting for ring space,
           including OS/2's partially accepted conversion buffer. */
        started = rex_time_now();
        rex_proc_release(proc);
        (void)CHECK_INT(
            self,
            "release exhausted capture under 1000ms",
            1,
            elapsed_ms(started, rex_time_now()) < 1000U
        );
        rex_source_release(source);
        rex_spawner_close(spawner);
        rex_loop_close(loop);
        rex_block_pool_free(&pool);
    }
}

static void test_native_pipe_identity(peer *self)
{
#if defined(REX_PLATFORM_OS2)
    rex_loop *loops[2] = {NULL, NULL};
    rex_spawner *spawners[2] = {NULL, NULL};
    rex_proc *procs[2] = {NULL, NULL};
    rex_source *sources[2] = {NULL, NULL};
    rex_block_pool pool;
    rex_spawn_req request;
    rex_error error;
    unsigned iteration;
    unsigned slot;
    char command[PEER_PATH_BYTES * 2U];

    if (rex_block_pool_init(&pool, 16384U, 8U, &error) != REX_OK) {
        FAIL(self, "pipe identity pool");
        return;
    }
    snprintf(command, sizeof(command), "%s --bytes 1048576", self->environment.self_command);
    for (iteration = 0U; iteration < 8U; ++iteration) {
        rex_source_view view;
        rex_event event;
        rex_result result;
        rex_time deadline;
        rex_size copied = 0U;
        char prefix[31];

        slot = iteration % 2U;
        result = rex_loop_open(&loops[slot], &error);
        if (result == REX_OK)
            result = rex_spawner_open(&spawners[slot], &error);
        if (result == REX_OK)
            rex_loop_set_reaper(loops[slot], rex_spawner_reap, spawners[slot]);
        if (result == REX_OK)
            result = rex_source_open(&sources[slot], loops[slot], 1U, sizeof(prefix), &error);
        if (result == REX_OK) {
            memset(&request, 0, sizeof(request));
            request.shell = self->environment.shell;
            request.command = command;
            request.source = sources[slot];
            request.spawn_timeout_ms = 5000U;
            result = rex_spawn(spawners[slot], &pool, &request, 1U, &procs[slot], &error);
        }
        if (result != REX_OK) {
            failf_at(
                self,
                __FILE__,
                __LINE__,
                "pipe identity spawn %u failed: %s (%s)",
                iteration,
                error.message,
                rex_result_name(result)
            );
            break;
        }
        deadline = after_ms(rex_time_now(), 5000U);
        do {
            copied = rex_source_read(sources[slot], 0U, prefix, sizeof(prefix), &view);
            if (copied == sizeof(prefix) || view.capture != REX_CAPTURE_OPEN)
                break;
            (void)peer_loop_wait(self, loops[slot], &event, 20U);
        } while (rex_time_before(rex_time_now(), deadline));
        if (!CHECK_INT(self, "pipe identity child holds output client", sizeof(prefix), copied))
            break;
        if (!CHECK_INT(
                self,
                "pipe identity child remains running",
                REX_PROCESS_RUNNING,
                view.process
            ))
            break;
        /* The same token is used by every new loop. Start its child while
           the preceding child still owns its pipe clients, then immediately
           retire that loop. No allocator address or reaper timing is assumed. */
        if (iteration != 0U) {
            unsigned previous = 1U - slot;

            rex_proc_release(procs[previous]);
            procs[previous] = NULL;
            rex_source_release(sources[previous]);
            sources[previous] = NULL;
            if (spawners[previous] != NULL) {
                rex_spawner_close(spawners[previous]);
                spawners[previous] = NULL;
            }
            if (loops[previous] != NULL) {
                rex_loop_close(loops[previous]);
                loops[previous] = NULL;
            }
        }
    }
    (void)CHECK_INT(self, "pipe identity repeated port spawns", 8, iteration);
    for (slot = 0U; slot < 2U; ++slot) {
        if (procs[slot] != NULL)
            rex_proc_release(procs[slot]);
        rex_source_release(sources[slot]);
        if (spawners[slot] != NULL)
            rex_spawner_close(spawners[slot]);
        if (loops[slot] != NULL)
            rex_loop_close(loops[slot]);
    }
    rex_block_pool_free(&pool);
#else
    case_skip(self, "OS/2 pipe identity only");
#endif
}

static void test_capture_failure_notice(peer *self)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_source_view view;
    rex_event event;
    rex_error error;
    rex_size written = 0U;
    char prefix[16];
    unsigned with_prefix;

    if (rex_loop_open(&loop, &error) != REX_OK) {
        FAIL(self, "capture failure notice port");
        return;
    }
    for (with_prefix = 0U; with_prefix < 2U; ++with_prefix) {
        if (rex_source_open(&source, loop, 11U, sizeof(prefix), &error) != REX_OK) {
            FAIL(self, "capture failure notice source");
            break;
        }
        if (with_prefix) {
            (void)CHECK_INT(
                self,
                "failure prefix accepted",
                REX_OK,
                rex_source_write(source, "accepted-prefix", 15U, &written)
            );
            (void)CHECK_INT(self, "failure prefix size", 15, written);
        }
        rex_source_finish(source, REX_ERR_IO, REX_SOURCE_ERROR_READ, 23UL);
        rex_source_exited(source, 49, 0, REX_OK, 0UL);
        (void)CHECK_INT(self, "failure ready notice", 1, peer_loop_wait(self, loop, &event, 100U));
        (void)CHECK_INT(
            self,
            "failure notice identity",
            1,
            event.source == source && event.token == 11U
        );
        (
            void
        )CHECK_INT(self, "failure and exit notice coalesce", 0, peer_loop_poll(self, loop, &event));
        (void)CHECK_INT(
            self,
            "failure retained prefix",
            with_prefix ? 15 : 0,
            rex_source_read(source, 0U, prefix, sizeof(prefix), &view)
        );
        if (with_prefix)
            (
                void
            )CHECK_INT(self, "failure prefix bytes", 0, memcmp(prefix, "accepted-prefix", 15U));
        (void)CHECK_INT(self, "capture failure snapshot", REX_CAPTURE_FAILED, view.capture);
        (void)CHECK_INT(self, "capture failure stage", REX_SOURCE_ERROR_READ, view.error_stage);
        (void)CHECK_INT(self, "capture failure native error", 23, view.native_error);
        (void)CHECK_INT(self, "capture failure preserves exit", 49, view.exit_code);
        rex_source_finish(source, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
        (void)rex_source_read(source, 0U, NULL, 0U, &view);
        (void)CHECK_INT(self, "capture failure immutable", REX_CAPTURE_FAILED, view.capture);
        rex_source_release(source);
        source = NULL;
    }
    rex_source_release(source);
    rex_loop_close(loop);
}

static const peer_case peer_cases[] = {
    {"exec output and exit", test_exec_output_and_exit},
    {"config workdir", test_config_workdir},
    {"request workdir", test_request_workdir},
    {"config shell", test_config_shell},
    {"request shell", test_request_shell},
    {"utf8 roundtrip", test_utf8_roundtrip},
    {"invalid utf8 input", test_invalid_utf8_input},
    {"raw output", test_output_high_bytes},
    {"binary output UTF-8", test_binary_output_is_utf8},
    {"child locale", test_child_locale},
    {"slash workdir", test_workdir_slash},
    {"encoding api", test_encoding_api},
    {"exec nonzero exit", test_exec_nonzero_exit},
    {"non-PTY input rejected", test_non_pty_input_rejected},
    {"empty poll", test_empty_poll},
    {"interrupt", test_interrupt},
    {"stop and release", test_stop_and_release},
    {"release", test_release},
    {"takeover timeout", test_takeover_timeout},
    {"output reset detaches", test_output_reset_detaches_session},
    {"input timeout", test_input_timeout},
    {"large output", test_large_output},
    {"native capture window", test_native_capture_window},
    {"native capture encoding window", test_native_capture_encoding_window},
    {"native capture release exhausted", test_native_capture_release_exhausted},
    {"native pipe identity", test_native_pipe_identity},
    {"capture failure notice", test_capture_failure_notice},
    {"two sessions", test_two_sessions},
    {"committed release", test_committed_release},
    {"committed before terminal", test_committed_before_terminal},
    {"output drain tail", test_output_drain_tail},
    {"output drain bound", test_output_drain_bound},
    {"abandon unknown", test_abandon_unknown},
    {"abandon live", test_abandon_live},
    {"abandon live reuse", test_abandon_live_reuse},
    {"abandon terminal", test_abandon_terminal},
    {"abandon output holder", test_abandon_output_holder},
    {"abandon duplicate", test_abandon_duplicate},
    {"bad shell", test_bad_shell},
    {"bad workdir", test_bad_workdir},
    {"tty rejected", test_tty_rejected},
    {"resume rejected", test_resume_rejected},
    {"resume replay", test_resume_replay},
    {"resume terminal replay", test_resume_terminal_replay},
    {"resume output drain", test_resume_preserves_output_drain},
    {"session limit", test_session_limit},
    {"spawn watchdog", test_spawn_watchdog},
    {"release after worker exit", test_release_after_worker_exit},
    {"release running child", test_release_running_child},
    {"fs case equal", test_fs_case_equal},
    {"file tools", test_file_tools},
    {"patch", test_patch},
    {"file upload credit", test_file_upload_credit},
    {"transfer malformed open", test_transfer_malformed_open},
    {"transfer destination error partial", test_transfer_destination_error_partial},
    {"transfer file", test_transfer_file},
    {"transfer path normalization", test_transfer_path_normalization},
    {"transfer directory exclude", test_transfer_directory_exclude},
    {"transfer huge file", test_transfer_large_file},
    {"transfer nested large", test_transfer_nested_large},
    {"transfer relative rejected", test_transfer_relative_rejected},
    {"transfer overwrite modes", test_transfer_overwrite_modes},
    {"transfer symlink modes", test_transfer_symlink_modes},
    {"transfer special files", test_transfer_special_files},
    {"transfer multi root and parents", test_transfer_multi_root_and_parents},
    {"transfer direct abort", test_transfer_direct_abort},
    {"direct output disconnect", test_direct_output_disconnect},
    {"peer close", test_peer_close},
    {"direct retention", test_direct_retention},
    {"direct rotation", test_direct_rotation}
};

static peer_case_result run_peer_case(peer *self, const peer_case *test)
{
    unsigned before = self->failures;

    self->case_name = test->name;
    self->case_skip_reason = NULL;
    self->case_setup_failed = 0;
    if (self->transport_failed) {
        case_skip(self, "connection closed");
    } else {
        printf("CASE %s\n", self->case_name);
        fflush(stdout);
        test->run(self);
        if (self->failures != before) {
            /* Recover the connection as before; this does not reset the
               daemon or turn a failed case into a successful one. */
            if (reconnect_daemon(self, self->connection_id, sizeof(self->connection_id))) {
                self->transport_failed = 0;
                reset_case_state(self);
            } else {
                self->transport_failed = 1;
                fprintf(stderr, "CASE %s: transport reset failed\n", self->case_name);
            }
        }
        if (!self->transport_failed && !cleanup_tracked_sessions(self)) {
            self->transport_failed = 1;
            if (self->failures == before)
                FAIL(self, "session cleanup failed");
        }
        if (!self->transport_failed)
            reset_case_state(self);
    }
    if (self->case_setup_failed) {
        fprintf(stderr, "CASE %s: SETUP FAILURE\n", self->case_name);
        return PEER_CASE_SETUP_FAILED;
    }
    if (self->failures != before) {
        fprintf(stderr, "CASE %s: FAILED\n", self->case_name);
        return PEER_CASE_FAILED;
    }
    if (self->case_skip_reason != NULL) {
        printf("SKIP %s (%s)\n", self->case_name, self->case_skip_reason);
        return PEER_CASE_SKIPPED;
    }
    printf("CASE %s: PASSED\n", self->case_name);
    return PEER_CASE_PASSED;
}

static int run_stop_self(void)
{
    rex_loop *loop = NULL;
    rex_error err;

    rex_error_clear(&err);
    rex_stop_reset();
    if (rex_stop_install(&err) != REX_OK) {
        fprintf(stderr, "stop self-test: install failed: %s\n", err.message);
        return 1;
    }
    if (rex_stop_requested())
        return 1;
    if (raise(SIGTERM) != 0)
        return 1;
    if (!rex_stop_requested())
        return 1;
    if (raise(SIGTERM) != 0)
        return 1;
    if (!rex_stop_requested())
        return 1;
    rex_stop_reset();
    if (rex_stop_requested())
        return 1;
    rex_stop_request();
    if (rex_loop_open(&loop, &err) != REX_OK)
        return 1;
    if (!rex_stop_requested()) {
        rex_loop_close(loop);
        return 1;
    }
    rex_loop_close(loop);
    rex_stop_reset();
    printf("stop self-test passed\n");
    return 0;
}

static int program_main(int argc, char **argv)
{
    /* The peer records are large; keep them in BSS rather than the small
       OS/2 main stack. This driver runs one session per process. */
    static peer self;
    static char long_command_storage[PEER_PATH_BYTES + 32U];
    char directory[PEER_PATH_BYTES];
    char temp[PEER_PATH_BYTES];
    char daemon_name[64];
    char config_path[PEER_PATH_BYTES];
    char module_path[PEER_PATH_BYTES];
    const char *identity_path;
    char connection_id[PEER_MAX_ID];
    rex_u32 control_id = 0U;
    rex_u16 port = 0U;
    char separator;
    unsigned index;
    int argument;
    int list_cases = 0;
    int direct = 0;
    const char *case_name = NULL;
    const peer_case *selected_case = NULL;

    if (argc > 1 && strcmp(argv[1], "--spawn-helper") == 0)
        return rex_spawn_helper(argc, argv);
    if (argc == 2 && strcmp(argv[1], "--stop-self") == 0)
        return run_stop_self();
    if (argc == 3 && strcmp(argv[1], "--exit") == 0)
        return atoi(argv[2]);
    if (argc == 3 && strcmp(argv[1], "--bytes") == 0)
        return emit_bytes(atoi(argv[2]));
    if (argc == 2 && strcmp(argv[1], "--raw-bytes") == 0)
        return emit_raw_bytes(NULL);
    if (argc == 3 && strcmp(argv[1], "--raw-bytes") == 0)
        return emit_raw_bytes(argv[2]);
    if (argc == 2 && strcmp(argv[1], "--print-locale") == 0)
        return emit_locale();
    for (argument = 1; argument < argc; ++argument) {
        if (strcmp(argv[argument], "--direct") == 0) {
            direct = 1;
        } else if (strcmp(argv[argument], "--list") == 0) {
            list_cases = 1;
        } else if (strcmp(argv[argument], "--case") == 0 && case_name == NULL
                   && argument + 1 < argc) {
            case_name = argv[++argument];
        } else {
            fprintf(stderr, "usage: test-peer [--direct] [--list | --case <name>]\n");
            return 2;
        }
    }
    if (list_cases && case_name != NULL) {
        fprintf(stderr, "test-peer: --list and --case cannot be combined\n");
        return 2;
    }
    if (list_cases) {
        for (index = 0U; index < REX_ARRAY_SIZE(peer_cases); ++index)
            printf("%s\n", peer_cases[index].name);
        return 0;
    }
    if (case_name != NULL) {
        for (index = 0U; index < REX_ARRAY_SIZE(peer_cases); ++index) {
            if (strcmp(case_name, peer_cases[index].name) == 0) {
                selected_case = &peer_cases[index];
                break;
            }
        }
        if (selected_case == NULL) {
            fprintf(stderr, "test-peer: unknown case: %s\n", case_name);
            return 2;
        }
    }
    memset(&self, 0, sizeof(self));
    self.case_name = "setup";
    self.direct = direct;
    rex_buf_init(&self.daemon_log);
    rex_buf_init(&self.tx);
    for (index = 0U; index < PEER_MAX_STREAMS; ++index)
        rex_buf_init(&self.streams[index].input);

    if (rex_loop_open(&self.loop, NULL) != REX_OK) {
        NOTE("cannot open the platform loop");
        close_peer(&self, NULL);
        return 1;
    }
    if (rex_spawner_open(&self.spawner, NULL) != REX_OK) {
        NOTE("cannot open the platform spawner");
        close_peer(&self, NULL);
        return 1;
    }
    rex_loop_set_reaper(self.loop, rex_spawner_reap, self.spawner);
    self.environment.os2 = strcmp(rex_platform_name(), "os2") == 0;
    self.environment.shell = self.environment.os2 ? "cmd.exe" : "/bin/sh";
    if (!select_utf8_probe(self.utf8_probe, sizeof(self.utf8_probe)))
        self.utf8_probe[0] = '\0';
    separator = self.environment.os2 ? '\\' : '/';
    if (rex_block_pool_init(&self.blocks, 16384U, 8U, NULL) != REX_OK) {
        NOTE("cannot initialize the peer block pool");
        close_peer(&self, NULL);
        return 1;
    }

    identity_path = argv[0];
    {
        rex_error path_error;
        rex_error_clear(&path_error);
        if (rex_platform_self_path(module_path, sizeof(module_path), &path_error) == REX_OK) {
            identity_path = module_path;
        } else {
            fprintf(
                stderr,
                "WARN: cannot resolve the peer module path: %s; using argv[0]\n",
                path_error.message
            );
        }
    }
    if (!executable_directory(identity_path, directory, sizeof(directory))
        || !build_path(
            directory,
            executable_name(identity_path),
            separator,
            self.environment.self_command,
            sizeof(self.environment.self_command)
        )) {
        NOTE("the peer executable path is too long");
        close_peer(&self, NULL);
        return 1;
    }
    snprintf(
        long_command_storage,
        sizeof(long_command_storage),
        "%s --sleep 30000",
        self.environment.self_command
    );
    self.environment.long_command = long_command_storage;
    snprintf(
        daemon_name,
        sizeof(daemon_name),
        self.environment.os2 ? "%s.exe" : "%s",
        PEER_DAEMON_NAME
    );
    if (!local_command_name(
            daemon_name,
            self.environment.os2,
            self.environment.daemon_command,
            sizeof(self.environment.daemon_command)
        )
        || !temp_directory(temp, sizeof(temp), separator)
        || !build_path(temp, PEER_CONFIG_NAME, separator, config_path, sizeof(config_path))) {
        NOTE("the peer paths are too long");
        close_peer(&self, NULL);
        return 1;
    }
    if (!build_path(
            temp,
            CONFIG_WORKDIR_NAME,
            separator,
            self.config_workdir,
            sizeof(self.config_workdir)
        )
        || !build_path(
            temp,
            REQUEST_WORKDIR_NAME,
            separator,
            self.request_workdir,
            sizeof(self.request_workdir)
        )
        || !prepare_directory(self.config_workdir) || !prepare_directory(self.request_workdir)) {
        NOTE("cannot prepare the peer workdirs");
        close_peer(&self, NULL);
        return 1;
    }
    if (self.environment.os2) {
        snprintf(self.config_shell, sizeof(self.config_shell), "%s", self.environment.shell);
    } else if (!build_path(
                   temp,
                   PEER_CONFIG_SHELL_NAME,
                   separator,
                   self.config_shell,
                   sizeof(self.config_shell)
               )
               || !write_config_shell(&self, self.config_shell)) {
        NOTE("cannot create the peer config shell");
        close_peer(&self, NULL);
        return 1;
    }

    {
        rex_error error;
        rex_error_clear(&error);
        if (self.direct) {
            rex_net *probe = NULL;

            snprintf(self.listen_host, sizeof(self.listen_host), "%s", "127.0.0.1");
            if (rex_net_listen(self.listen_host, 0U, &probe, &port, &error) != REX_OK) {
                fprintf(stderr, "FAIL: cannot reserve a direct port: %s\n", error.message);
                close_peer(&self, NULL);
                return 1;
            }
            rex_net_close(probe);
            self.listen_port = port;
        } else if (rex_net_listen(NULL, 0U, &self.listener, &port, &error) != REX_OK) {
            fprintf(stderr, "FAIL: cannot listen on loopback: %s\n", error.message);
            close_peer(&self, NULL);
            return 1;
        }
    }
    if (!write_config(&self, config_path, port)) {
        NOTE("cannot write the peer daemon config");
        close_peer(&self, config_path);
        return 1;
    }
    if (!start_daemon(&self, directory, config_path)) {
        NOTE("cannot start the peer daemon");
        close_peer(&self, config_path);
        return 1;
    }
    if (self.direct) {
        if (!connect_daemon(&self)) {
            NOTE("cannot connect to the direct daemon");
            close_peer(&self, config_path);
            return 1;
        }
    } else {
        if (!accept_daemon(&self)) {
            NOTE("cannot accept the reverse daemon");
            close_peer(&self, config_path);
            return 1;
        }
        if (!receive_registration(&self)) {
            NOTE("cannot receive daemon registration");
            close_peer(&self, config_path);
            return 1;
        }
        if (!send_registration_ack(&self)) {
            NOTE("cannot acknowledge daemon registration");
            close_peer(&self, config_path);
            return 1;
        }
    }

    self.mux = rex_yamux_create(REX_YAMUX_MODE_CLIENT, NULL, NULL);
    if (self.mux == NULL) {
        NOTE("cannot create the yamux client");
        close_peer(&self, config_path);
        return 1;
    }
    if (!handshake_control(&self, &control_id, connection_id, sizeof(connection_id))) {
        close_peer(&self, config_path);
        return 1;
    }
    snprintf(self.connection_id, sizeof(self.connection_id), "%s", connection_id);

    {
        unsigned case_index;
        unsigned counts[4] = {0U, 0U, 0U, 0U};

        for (case_index = 0U; case_index < (unsigned)REX_ARRAY_SIZE(peer_cases); ++case_index) {
            peer_case_result result;

            if (selected_case != NULL && selected_case != &peer_cases[case_index])
                continue;
            result = run_peer_case(&self, &peer_cases[case_index]);
            ++counts[result];
            fflush(stdout);
        }
        printf(
            "peer cases: %u passed, %u failed, %u skipped, %u setup failures\n",
            counts[PEER_CASE_PASSED],
            counts[PEER_CASE_FAILED],
            counts[PEER_CASE_SKIPPED],
            counts[PEER_CASE_SETUP_FAILED]
        );
    }
    close_peer(&self, config_path);

    if (self.failures != 0U) {
        fprintf(stderr, "%u peer test failure(s) in %u checks\n", self.failures, self.checks);
        return 1;
    }
    printf("peer tests passed (%u checks)\n", self.checks);
    return 0;
}

static int peer_sleep_ms(int ms)
{
#if defined(REX_PLATFORM_OS2)
    DosSleep((ULONG)ms);
#else
    struct timespec delay;
    delay.tv_sec = ms / 1000;
    delay.tv_nsec = (long)(ms % 1000) * 1000000L;
    (void)nanosleep(&delay, NULL);
#endif
    return 0;
}

int main(int argc, char **argv)
{
    int result;
#if defined(REX_PLATFORM_OS2)
    /* --exit/--bytes helpers also return through CRT process teardown. */
    EXCEPTIONREGISTRATIONRECORD record;
#endif

    /* Failure diagnostics must survive a blocked child cleanup. */
    setvbuf(stderr, NULL, _IONBF, 0);
    if (argc == 3 && strcmp(argv[1], "--sleep") == 0)
        return peer_sleep_ms(atoi(argv[2]));
#if defined(REX_PLATFORM_OS2)
    rex_crash_install(&record);
#endif
    rex_stop_reset();
    if (rex_stop_install(NULL) != REX_OK) {
        fprintf(stderr, "peer: stop installation failed\n");
        return 1;
    }
    result = program_main(argc, argv);
#if defined(REX_PLATFORM_OS2)
    DosUnsetExceptionHandler(&record);
#endif
    return result;
}
