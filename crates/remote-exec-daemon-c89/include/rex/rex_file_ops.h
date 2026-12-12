#ifndef REX_FILE_OPS_H
#define REX_FILE_OPS_H

#include "rex/rex_fs.h"
#include "rex/rex_wire.h"
#include "rex/generated/wire_types.h"

#define REX_FILE_OP_INPUT_BYTES 4096U
#define REX_FILE_OP_MAX_SOURCE_BYTES (4U * 1024U * 1024U)

typedef struct rex_file_op rex_file_op;

typedef struct {
    const char *code;
    const char *phase;
    const char *reason;
    const char *encoding;
    char message[256];
    char encoding_storage[128];
    rex_bool has_cause;
    rex_fs_error cause;
} rex_file_failure;

/* Each operation owns its copied request, descriptors and buffers. workdir is
   the daemon's native configured base for relative UTF-8 paths; an empty base uses
   the current directory. Filesystem work begins at step, never at open.
   Non-OK open means no operation was created. Business rejection lives in op. */
rex_result rex_file_op_read_open(
    rex_file_op **out,
    const rex_wire_FileReadRequest *request,
    const char *workdir,
    rex_error *err
);
rex_result rex_file_op_write_open(
    rex_file_op **out,
    const rex_wire_FileWriteStart *request,
    const char *workdir,
    rex_error *err
);
rex_result rex_file_op_edit_open(
    rex_file_op **out,
    const rex_wire_FileEditRequest *request,
    const char *workdir,
    rex_error *err
);

/* A step advances text conversion and file I/O in bounded blocks, using budget
   as a work allowance rather than an exact count of bytes. REX_OK includes a business
   failure after all owned descriptors have been closed. No internal locks,
   workers or timers are used. Caller serializes calls to this one operation. */
rex_result rex_file_op_step(rex_file_op *op, rex_size budget, rex_bool *made_progress);
/* Copies a bounded prefix into the write operation. Zero accepted means step
   must drain its buffer, or a terminal failure has already been determined. */
rex_result
rex_file_op_write_input(rex_file_op *op, const void *bytes, rex_size len, rex_size *accepted);
void rex_file_op_input_end(rex_file_op *op);
/* Read output remains stable until consumed. Do not step past a pending block
   while its consumer is under backpressure. Completion follows its last block. */
rex_view rex_file_op_output(const rex_file_op *op);
void rex_file_op_output_consume(rex_file_op *op, rex_size len);
int rex_file_op_done(const rex_file_op *op);
int rex_file_op_failed(const rex_file_op *op);
const rex_file_failure *rex_file_op_failure(const rex_file_op *op);
const rex_wire_FileReadComplete *rex_file_op_read_result(const rex_file_op *op);
const rex_wire_FileWriteResponse *rex_file_op_write_result(const rex_file_op *op);
const rex_wire_FileEditResponse *rex_file_op_edit_result(const rex_file_op *op);
/* Cancellation closes owned resources before publishing a fixed failure.
   It cannot roll back a file already truncated or a prefix already written. */
void rex_file_op_cancel(rex_file_op *op, const char *code, const char *message);
void rex_file_op_free(rex_file_op *op);

#endif
