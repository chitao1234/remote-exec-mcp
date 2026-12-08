#ifndef REX_REVERSE_FILE_INTERNAL_H
#define REX_REVERSE_FILE_INTERNAL_H

#include "reverse_internal.h"

/* Each request is owned only by its link stream; no parallel request ledger. */
void reverse_file_release(exec_stream *stream);
int reverse_file_active(const link_state *link);
rex_result reverse_file_open(
    daemon_state *daemon,
    link_state *link,
    exec_stream *stream,
    rex_message_kind kind,
    rex_view body,
    rex_error *err
);
/* Bytes already buffered before request dispatch have already returned their
   mux credit. Mark that prefix once when the request envelope is consumed. */
void reverse_file_precredited(exec_stream *stream);
rex_result reverse_file_input(daemon_state *, link_state *, exec_stream *, rex_error *);
rex_result
reverse_file_data(daemon_state *, link_state *, exec_stream *, const void *, rex_size, rex_error *);
rex_result reverse_file_fin(daemon_state *, link_state *, exec_stream *, rex_error *);
rex_result reverse_file_flush(daemon_state *, link_state *, rex_bool *, rex_error *);
rex_result reverse_file_expire(daemon_state *, link_state *, rex_time, rex_error *);

#endif
