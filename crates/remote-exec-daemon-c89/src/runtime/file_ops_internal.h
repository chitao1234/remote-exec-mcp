#ifndef REX_FILE_OPS_INTERNAL_H
#define REX_FILE_OPS_INTERNAL_H

#include "rex/rex_file_ops.h"
#include "rex/rex_utf8.h"

typedef enum {
    FILE_READ,
    FILE_WRITE,
    FILE_EDIT
} file_kind;
typedef enum {
    FILE_PREPARE,
    FILE_READ_DATA,
    FILE_PROBE,
    FILE_OPEN_OUTPUT,
    FILE_WRITE_DATA,
    FILE_EDIT_LOAD,
    FILE_EDIT_MATCH,
    FILE_EDIT_OUTPUT,
    FILE_TERMINAL
} file_phase;

struct rex_file_op {
    file_kind kind;
    file_phase phase;
    char *path;
    rex_fs_file *file;
    rex_file_failure failure;
    rex_bool failed;
    rex_bool terminal;
    rex_bool input_end;
    rex_u64 progress;
    rex_utf8_validator utf8;
    rex_u8 input[REX_FILE_OP_INPUT_BYTES];
    rex_size input_at;
    rex_size input_len;
    union {
        struct {
            rex_u8 output[REX_FILE_OP_INPUT_BYTES];
            rex_size output_at;
            rex_size output_len;
            rex_u8 character[4];
            rex_size character_len;
            rex_u64 start, end, line;
            rex_bool active, pending_cr;
            rex_wire_FileReadComplete result;
        } read;
        struct {
            rex_u64 expected, received, probed;
            rex_u8 carry[4];
            rex_size carry_len;
            rex_bool last_newline;
            rex_wire_FileWriteResponse result;
        } write;
        struct {
            rex_u8 *source;
            rex_size source_len, source_cap;
            rex_u8 *old_text, *new_text;
            rex_size old_len, new_len;
            rex_bool replace_all;
            rex_size scan_at, checked, hash_at;
            rex_u64 needle_hash, window_hash, power;
            rex_bool search_advance;
            unsigned segment;
            rex_size emit_at, match_at, replacement_at;
            rex_bool last_newline, has_output;
            rex_wire_FileEditResponse result;
        } edit;
    } work;
};

void file_fail(
    rex_file_op *op,
    const char *code,
    const char *phase,
    const char *message,
    const rex_fs_error *cause
);
int file_close(rex_file_op *op, const char *phase);
void file_complete(rex_file_op *op);
void file_read_step(rex_file_op *op, rex_size *budget);
void file_edit_step(rex_file_op *op, rex_size *budget);
void file_count_lines(const rex_u8 *bytes, rex_size len, rex_u64 *lines, rex_bool *last_newline);

#endif
