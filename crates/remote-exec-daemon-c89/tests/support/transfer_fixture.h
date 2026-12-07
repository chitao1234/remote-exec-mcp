#ifndef TRANSFER_FIXTURE_H
#define TRANSFER_FIXTURE_H

#include "rex/rex_transfer.h"
#include "rex/rex_wire.h"

#define CHECK(condition) \
    do { \
        if (!(condition)) \
            tf_check_failed(__FILE__, __LINE__, #condition); \
    } while (0)

typedef struct {
    rex_message_kind kind;
    rex_size offset;
    rex_size len;
} tf_frame;

typedef struct {
    rex_transfer *transfer;
    rex_transfer_limits limits;
    rex_u16 minor;
    int blocked;
    rex_result send_result;
    rex_u32 window;
    tf_frame frames[128];
    unsigned count;
    rex_buf bytes;
    void (*after_frame)(void *ctx, rex_message_kind kind);
    void *frame_ctx;
    char root_names[2][256];
    unsigned roots;
} tf_peer;

/* Each case resets faults before creating fixtures. These helpers use only
   the public transfer/port boundaries and retain no state between cases. */
void tf_reset_faults(void);
void tf_begin_file_import(tf_peer *peer, const char *path, rex_u64 size);
rex_wire_ErrorReply tf_source_error(void);
void tf_check_failed(const char *file, unsigned line, const char *condition);
rex_str tf_str(const char *text);
int tf_text_is(rex_str text, const char *expected);
int tf_path_is(rex_str text, const char *expected);
int tf_details_contain(rex_extensions details, const char *text);
void tf_peer_init(tf_peer *peer);
void tf_peer_free(tf_peer *peer);
unsigned tf_count(const tf_peer *peer, rex_message_kind kind);
rex_view tf_last(const tf_peer *peer, rex_message_kind kind);
rex_result tf_open_import(tf_peer *peer, const rex_wire_ImportOpen *open);
rex_result tf_open_export(tf_peer *peer, const rex_wire_ExportOpen *open);
void tf_read_accept(tf_peer *peer, rex_wire_TransferAccept *accept, rex_arena *arena);
void tf_import(
    tf_peer *peer,
    const char *destination,
    rex_wire_TransferOverwrite overwrite,
    unsigned roots,
    rex_wire_RootKind kind
);
void tf_export(tf_peer *peer, const char *source);
void tf_accept_export(tf_peer *peer);
rex_result tf_flush(tf_peer *peer);
void tf_drain(tf_peer *peer);
rex_result tf_process_body(tf_peer *peer, rex_message_kind kind, const rex_buf *body);
rex_result tf_start_root(tf_peer *peer, unsigned index);
rex_result
tf_entry(tf_peer *peer, unsigned root, const char *relative, rex_wire_EntryKind kind, rex_u64 size);
rex_result tf_data(tf_peer *peer, const char *text);
rex_result tf_end_entry(tf_peer *peer);
rex_result tf_complete(tf_peer *peer);
rex_result tf_peer_error(tf_peer *peer, const rex_wire_ErrorReply *error);
void tf_error(tf_peer *peer, const char *code, rex_wire_ErrorReply *error, rex_arena *arena);
void tf_summary(tf_peer *peer, rex_wire_TransferComplete *complete, rex_arena *arena);
const rex_wire_TransferComplete *
tf_partial(const rex_wire_ErrorReply *error, rex_wire_DestinationState state, rex_size committed);

/* All fixtures remain below the caller's current directory. */
void tf_tempdir(char *path, rex_size capacity);
void tf_write_file(const char *path, const char *text);
void tf_read_file(const char *path, char *data, rex_size capacity, rex_size *got);
int tf_exists(const char *path);
void tf_mkdir(const char *path);
void tf_remove_tree(const char *path);
int tf_has_symlinks(void);

#endif
