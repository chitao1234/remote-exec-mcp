#ifndef REX_PIPE_OS2_INTERNAL_H
#define REX_PIPE_OS2_INTERNAL_H

#include "native_os2_internal.h"

#define REX_OS2_PIPE_BYTES 4096U
#define REX_OS2_OUTPUT_BYTES 16384U
#define REX_OS2_PIPE_NAME_BYTES 64U

rex_result
rex_os2_make_pipe_names(char *stdin_name, char *output_name, rex_size capacity, rex_error *err);
rex_result rex_os2_create_named_pipe(
    const char *name,
    ULONG access,
    ULONG buffer_size,
    HPIPE *server_out,
    HFILE *client_out,
    rex_error *err
);

#endif
