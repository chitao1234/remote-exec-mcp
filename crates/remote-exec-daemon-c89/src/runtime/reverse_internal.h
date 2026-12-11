#ifndef REX_REVERSE_INTERNAL_H
#define REX_REVERSE_INTERNAL_H

#include "rex/rex_block.h"
#include "rex/rex_envelope.h"
#include "rex/rex_net.h"
#include "rex/rex_reverse.h"
#include "rex/rex_runtime.h"
#include "rex/rex_transfer.h"
#include "rex/rex_yamux.h"
#include "rex/generated/contract.h"
#include "rex/generated/messages.h"
#include "rex/generated/wire_types.h"

typedef enum {
    REVERSE_WAIT_HELLO = 0,
    REVERSE_WAIT_ACTIVATE,
    REVERSE_DONE
} reverse_link_phase;

typedef enum {
    REVERSE_STREAM_UNKNOWN = 1,
    REVERSE_STREAM_EXEC,
    REVERSE_STREAM_REQUEST,
    REVERSE_STREAM_RELEASE_WAIT,
    REVERSE_STREAM_INPUT,
    REVERSE_STREAM_TRANSFER,
    REVERSE_STREAM_FILE,
    REVERSE_STREAM_REPLY
} reverse_stream_role;

#define REVERSE_MAX_STREAMS 32
#define REVERSE_MAX_TRANSFERS 4U
#define REVERSE_TRANSFER_FLUSH_BYTES (256U * 1024U)
#define REVERSE_TRANSFER_FRAMES_PER_TURN 4U
#define REVERSE_OUTPUT_WINDOW_MARGIN 64U
#define REVERSE_TX_BATCH_BYTES (64U * 1024U)
#define REVERSE_INPUT_BUDGET 65536U
#define REVERSE_INPUT_SLACK (2U * REX_YAMUX_MAX_FRAME_DATA)
#define REVERSE_EVENT_BUDGET 256U
#define REVERSE_WAIT_ACTIVE 5U
#define REVERSE_WAIT_BUSY 1U
#define REVERSE_WAIT_IDLE 10U
#define REVERSE_PORT_BUDGET 64U
#define REVERSE_OUTPUT_QUANTUM (64U * 1024U)
#define REVERSE_MIN_REPLAY_BYTES 4U
#define REVERSE_HANDSHAKE_TIMEOUT_MS 10000U
#define REVERSE_CONNECT_TIMEOUT_MS 5000U
#define REVERSE_RECONNECT_MIN_MS 250U
#define REVERSE_RECONNECT_MAX_MS 10000U
#define REVERSE_OUTPUT_DRAIN_MS 3000U

typedef struct exec_session exec_session;
typedef struct link_state link_state;
typedef struct reverse_file_request reverse_file_request;

typedef enum {
    EXEC_SOURCE_RUNNING = 0,
    EXEC_SOURCE_STOPPING,
    EXEC_SOURCE_EXITED,
    EXEC_SOURCE_TERMINAL
} exec_source_phase;

typedef enum {
    EXEC_RETIRE_NONE = 0,
    EXEC_RETIRE_ABANDONING
} exec_retirement_phase;

typedef enum {
    EXEC_DISPOSE_TERMINATE = 0,
    EXEC_DISPOSE_RETIRED
} exec_disposition;

typedef struct {
    rex_u32 stream_id;
    int opened;
    int takeover;
    int replay_sent;
    int terminal_sent;
    rex_u64 sent_offset;
} exec_attachment;

typedef struct {
    exec_retirement_phase phase;
    rex_time deadline;
} exec_retire;

typedef struct {
    exec_attachment attachment;
    rex_time detached_since;
    rex_time drain_deadline;
    exec_source_phase source_phase;
    rex_wire_SourceTerminal terminal;
    exec_retire retire;
} reverse_exec_state;

/* The link owns stream slots and their buffers/references. Exec and transfer
   handlers borrow a slot only during the owning event-loop turn. */
typedef struct {
    rex_u32 id;
    reverse_stream_role role;
    rex_buf input;
    rex_u64 content_bytes;
    rex_u64 received;
    char interrupt_data[8];
    rex_size interrupt_len;
    int input_rejected;
    rex_time deadline;
    exec_session *session;
    reverse_file_request *file;
} exec_stream;

struct exec_session {
    exec_session *next;
    rex_u64 token;
    rex_proc *proc;
    rex_time started;
    char owner_broker_id[64];
    char id[32];
    rex_source *source;
    reverse_exec_state state;
};

/* Session and replay ownership belongs to reverse_exec.c. */
typedef struct {
    exec_session *sessions;
    exec_session *flush_cursor;
    unsigned max_open_sessions;
    char *output_buffer;
    rex_size output_capacity;
} exec_broker_state;

/* The transport owns the socket; yamux owns all pending output and its offset. */
typedef struct {
    rex_net *net;
} reverse_transport_state;

typedef struct {
    rex_transfer *transfer;
    rex_u32 stream_id;
} reverse_transfer_slot;

typedef struct {
    reverse_transfer_slot slots[REVERSE_MAX_TRANSFERS];
    unsigned count;
} reverse_transfer_state;

/* Non-owning selections; reverse_link.c owns activation and replacement. */
typedef struct {
    link_state *active;
    link_state *candidate;
} reverse_link_registry;

struct link_state {
    reverse_transport_state transport;
    rex_yamux *mux;
    rex_u32 control_id;
    reverse_link_phase state;
    rex_buf control_input;
    rex_buf control_reply;
    rex_message_kind control_reply_kind;
    /* Link-owned decode scratch, borrowed by one synchronous handler at a time. */
    rex_arena arena;
    char connection[17];
    char observed_connection[17];
    char broker_id[64];
    rex_u16 protocol_minor;
    rex_time handshake_deadline;
    rex_time next_ping;
    rex_time ping_deadline;
    rex_u32 ping_value;
    rex_u32 missed_pongs;
    rex_bool ping_pending;
    rex_bool ping_queued;
    exec_stream streams[REVERSE_MAX_STREAMS];
    reverse_transfer_state transfer;
};

typedef struct {
    rex_core *core;
    char instance_text[40];
    char hostname[64];
    rex_wire_InstanceId instance_id;
    unsigned long session_counter;
    exec_broker_state exec;
    reverse_link_registry links;
} daemon_state;

#endif
