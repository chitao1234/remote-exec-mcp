#ifndef REX_PATCH_INTERNAL_H
#define REX_PATCH_INTERNAL_H

#include "file_ops_internal.h"

#define PATCH_MAX_INPUT_BYTES (4U * 1024U * 1024U)
#define PATCH_MAX_FILE_BYTES (4U * 1024U * 1024U)
#define PATCH_IO_BYTES 16384U

rex_result rex_file_op_patch_open(
    rex_file_op **out,
    const rex_wire_PatchApplyRequest *request,
    const char *workdir,
    rex_size max_envelope_bytes,
    rex_bool allow_apply_patch,
    rex_error *err
);
void patch_step(rex_file_op *op, rex_size *budget);
void patch_free(rex_file_op *op);
const rex_wire_PatchApplyResponse *rex_file_op_patch_result(const rex_file_op *op);
rex_result patch_build_error_details(const rex_file_op *op, rex_buf *details, rex_error *err);

#endif
