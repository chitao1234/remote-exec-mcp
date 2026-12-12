#include "patch_internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct rex_patch_op rex_patch_op;

#if defined(REX_PLATFORM_OS2)
#include "rex/rex_encoding.h"
#endif

#define PATCH_NO_INDEX 0xFFFFFFFFU
#define PATCH_MAX_OUTPUT_BYTES (PATCH_MAX_FILE_BYTES + PATCH_MAX_INPUT_BYTES + 4096U)

typedef struct {
    rex_u32 off;
    rex_u32 len;
} patch_slice;

typedef struct {
    rex_u32 off;
    rex_u32 len;
} patch_line;

typedef enum {
    PATCH_ADD,
    PATCH_DELETE,
    PATCH_UPDATE
} patch_action_kind;

typedef struct {
    patch_slice context;
    rex_u32 old_first;
    rex_u32 old_count;
    rex_u32 new_first;
    rex_u32 new_count;
    rex_u32 added_first;
    rex_u32 added_count;
    rex_bool eof;
} patch_hunk;

typedef struct {
    patch_action_kind kind;
    patch_slice path;
    patch_slice move_to;
    rex_u32 hunk_first;
    rex_u32 hunk_count;
    rex_u32 add_first;
    rex_u32 add_count;
} patch_action;

typedef struct {
    rex_u32 begin;
    rex_u32 end;
    rex_bool consume_context;
} patch_span;

typedef enum {
    PARSE_BEGIN,
    PARSE_ENV,
    PARSE_ACTION,
    PARSE_ADD,
    PARSE_MOVE,
    PARSE_HUNKS,
    PARSE_HUNK_BODY,
    PARSE_EOF_BLANK,
    PARSE_END,
    PARSE_DONE
} patch_parse_phase;

typedef enum {
    PATCH_PHASE_PARSE,
    PATCH_PHASE_NEXT_ACTION,
    PATCH_PHASE_READ,
    PATCH_PHASE_INDEX,
    PATCH_PHASE_MATCH,
    PATCH_PHASE_BUILD_OUTPUT,
    PATCH_PHASE_OPEN_OUTPUT,
    PATCH_PHASE_WRITE_OUTPUT,
    PATCH_PHASE_FINISH_ACTION,
    PATCH_PHASE_DONE
} patch_phase;

typedef enum {
    MATCH_IDLE,
    MATCH_SEEK_CONTEXT,
    MATCH_PREFIX,
    MATCH_SCAN,
    MATCH_EOF
} patch_match_phase;

typedef struct {
    patch_match_phase phase;
    unsigned mode;
    rex_u32 start;
    rex_u32 candidate;
    rex_u32 verify;
    rex_u32 prefix_at;
    rex_u32 scan_at;
    rex_u32 limit;
    rex_u32 frontier;
    rex_u32 hunk_at;
    patch_span span;
} patch_match_state;

struct rex_patch_op {
    rex_buf text;
    rex_buf old_lines;
    rex_buf new_lines;
    rex_buf added_lines;
    rex_buf hunks;
    rex_buf actions;
    rex_buf spans;

    patch_parse_phase parse_phase;
    rex_size parse_at;
    rex_size line_next;
    patch_line line;
    rex_bool line_ready;
    rex_bool parse_done;
    rex_u32 current_action;
    rex_u32 current_hunk;
    patch_slice environment;

    char *workdir;
    char *display_workdir;
    char *encoding_label;
    char *native_path;
    char *native_dest;
    rex_bool move_pending;

    patch_phase phase;
    rex_u32 action_index;
    rex_buf source;
    rex_buf offsets;
    rex_buf prefix;
    rex_u32 source_count;
    rex_bool source_sentinel;
    rex_size index_at;
    rex_bool index_started;
    rex_bool source_done;
    const char *line_ending;
    patch_match_state match;
    rex_u32 span_count;

    rex_buf output;
    rex_size output_at;
    rex_bool output_final;
    rex_bool output_opened;
    rex_bool build_started;
    rex_bool build_done;
    rex_u32 build_hunk;
    rex_u32 build_stage;
    rex_size build_emit;
    rex_u32 build_line;
    rex_u32 build_line_end;
    rex_u32 out_lines;
    rex_bool out_last_empty;

    rex_buf summary;
    rex_buf response;
    rex_buf updated;
    rex_buf updated_strings;
    rex_wire_PatchApplyResponse result;
    rex_bool terminal;
};

static rex_view patch_view(const rex_buf *buf, rex_size off, rex_size len)
{
    rex_view view;

    view.data = buf->data + off;
    view.len = len;
    return view;
}

static patch_slice patch_slice_make(rex_size off, rex_size len)
{
    patch_slice slice;

    slice.off = (rex_u32)off;
    slice.len = (rex_u32)len;
    return slice;
}

static int patch_ws(rex_u8 value)
{
    return value == (rex_u8)' ' || value == (rex_u8)'\t' || value == (rex_u8)'\r'
           || value == (rex_u8)'\n' || value == (rex_u8)'\v' || value == (rex_u8)'\f';
}

static rex_view patch_trim_view(rex_view view)
{
    rex_size start = 0U;
    rex_size end = view.len;

    while (start < end && patch_ws(view.data[start]))
        ++start;
    while (end > start && patch_ws(view.data[end - 1U]))
        --end;
    view.data += start;
    view.len = end - start;
    return view;
}

static patch_slice patch_trim_slice(const rex_patch_op *op, patch_slice slice)
{
    rex_view view = patch_trim_view(patch_view(&op->text, slice.off, slice.len));

    return patch_slice_make((rex_size)(view.data - op->text.data), view.len);
}

static int patch_equal_view(rex_view view, const char *text)
{
    rex_size length = strlen(text);

    return view.len == length && (length == 0U || memcmp(view.data, text, length) == 0);
}

static int patch_prefix_view(rex_view view, const char *prefix)
{
    rex_size length = strlen(prefix);

    return view.len >= length && memcmp(view.data, prefix, length) == 0;
}

static patch_slice patch_after_prefix(rex_patch_op *op, rex_view line, const char *prefix)
{
    rex_size length = strlen(prefix);
    patch_slice slice;

    slice.off = (rex_u32)((line.data - op->text.data) + length);
    slice.len = (rex_u32)(line.len - length);
    return patch_trim_slice(op, slice);
}

static int patch_slice_empty(const rex_patch_op *op, patch_slice slice)
{
    return patch_trim_view(patch_view(&op->text, slice.off, slice.len)).len == 0U;
}

static rex_view patch_line_view(const rex_patch_op *op)
{
    return patch_view(&op->text, op->line.off, op->line.len);
}

static int patch_structural(rex_view trimmed)
{
    return patch_prefix_view(trimmed, "*** ");
}

static void *patch_array_append(rex_buf *array, rex_size item_size)
{
    rex_size offset = array->len;

    if (rex_buf_reserve(array, offset + item_size, NULL) != REX_OK)
        return NULL;
    memset(array->data + offset, 0, item_size);
    array->len = offset + item_size;
    return array->data + offset;
}

static patch_action *patch_action_at(rex_patch_op *op, rex_u32 index)
{
    return (patch_action *)(op->actions.data + (rex_size)index * sizeof(patch_action));
}

static patch_hunk *patch_hunk_at(rex_patch_op *op, rex_u32 index)
{
    return (patch_hunk *)(op->hunks.data + (rex_size)index * sizeof(patch_hunk));
}

static patch_line *patch_line_at(const rex_buf *array, rex_u32 index)
{
    return (patch_line *)(array->data + (rex_size)index * sizeof(patch_line));
}

static patch_span *patch_span_at(rex_patch_op *op, rex_u32 index)
{
    return (patch_span *)(op->spans.data + (rex_size)index * sizeof(patch_span));
}

static void patch_fail(rex_file_op *file, const char *code, const char *reason, const char *message)
{
    file->failure.reason = reason;
    file_fail(file, code, "patch", message, NULL);
    file->patch->terminal = REX_TRUE;
}

static void patch_fail_encoding(rex_file_op *file, rex_str label)
{
    rex_size length = label.data != NULL ? label.len : 0U;
    rex_size index;

    if (length >= sizeof(file->failure.encoding_storage))
        length = sizeof(file->failure.encoding_storage) - 1U;
    for (index = 0U; index < length && label.data[index] != '\0'; ++index)
        file->failure.encoding_storage[index] = label.data[index];
    file->failure.encoding_storage[index] = '\0';
    file->failure.encoding = file->failure.encoding_storage;
    patch_fail(file, "bad_request", "unsupported_text_encoding", "unsupported text encoding");
}

static void patch_fail_fs(
    rex_file_op *file,
    const char *code,
    const char *reason,
    const char *message,
    const rex_fs_error *cause
)
{
    file->failure.reason = reason;
    file_fail(file, code, "patch", message, cause);
    file->patch->terminal = REX_TRUE;
}

static int patch_read_line(rex_patch_op *op)
{
    rex_size at;
    rex_size start;
    rex_size end;
    rex_size next;

    if (op->parse_at >= op->text.len)
        return 0;
    at = op->parse_at;
    start = at;
    while (at < op->text.len && op->text.data[at] != (rex_u8)'\n')
        ++at;
    end = at;
    next = at < op->text.len ? at + 1U : at;
    if (end > start && op->text.data[end - 1U] == (rex_u8)'\r')
        --end;
    op->line.off = (rex_u32)start;
    op->line.len = (rex_u32)(end - start);
    op->line_next = next;
    op->line_ready = REX_TRUE;
    return 1;
}

static void patch_advance_line(rex_file_op *file, rex_patch_op *op)
{
    op->parse_at = op->line_next;
    op->line_ready = REX_FALSE;
    ++file->progress;
}

static int patch_append_line(rex_file_op *file, rex_buf *array, rex_size off, rex_size len)
{
    patch_line line;

    line.off = (rex_u32)off;
    line.len = (rex_u32)len;
    if (rex_buf_append(array, &line, sizeof(line), NULL) != REX_OK) {
        patch_fail(file, "patch_failed", "internal_error", "patch line allocation failed");
        return 0;
    }
    return 1;
}

static int patch_start_action(rex_patch_op *op, patch_action_kind kind, patch_slice path)
{
    patch_action *action;

    action = (patch_action *)patch_array_append(&op->actions, sizeof(patch_action));
    if (action == NULL)
        return 0;
    action->kind = kind;
    action->path = path;
    action->hunk_first = (rex_u32)(op->hunks.len / sizeof(patch_hunk));
    action->add_first = (rex_u32)(op->added_lines.len / sizeof(patch_line));
    op->current_action = (rex_u32)(op->actions.len / sizeof(patch_action)) - 1U;
    op->current_hunk = PATCH_NO_INDEX;
    return 1;
}

static int patch_start_hunk(rex_patch_op *op, patch_slice context)
{
    patch_hunk *hunk;
    patch_action *action;

    hunk = (patch_hunk *)patch_array_append(&op->hunks, sizeof(patch_hunk));
    if (hunk == NULL)
        return 0;
    hunk->context = context;
    hunk->old_first = (rex_u32)(op->old_lines.len / sizeof(patch_line));
    hunk->new_first = (rex_u32)(op->new_lines.len / sizeof(patch_line));
    hunk->added_first = (rex_u32)(op->added_lines.len / sizeof(patch_line));
    op->current_hunk = (rex_u32)(op->hunks.len / sizeof(patch_hunk)) - 1U;
    if (op->current_action != PATCH_NO_INDEX) {
        action = patch_action_at(op, op->current_action);
        ++action->hunk_count;
    }
    return 1;
}

static void patch_finish_hunk(rex_patch_op *op, int eof)
{
    patch_hunk *hunk;
    patch_action *action;

    if (op->current_hunk == PATCH_NO_INDEX)
        return;
    hunk = patch_hunk_at(op, op->current_hunk);
    hunk->eof = eof ? REX_TRUE : REX_FALSE;
    hunk->old_count = (rex_u32)(op->old_lines.len / sizeof(patch_line)) - hunk->old_first;
    hunk->new_count = (rex_u32)(op->new_lines.len / sizeof(patch_line)) - hunk->new_first;
    hunk->added_count = (rex_u32)(op->added_lines.len / sizeof(patch_line)) - hunk->added_first;
    if (op->current_action != PATCH_NO_INDEX) {
        action = patch_action_at(op, op->current_action);
        action->add_count = (rex_u32)(op->added_lines.len / sizeof(patch_line)) - action->add_first;
    }
    op->current_hunk = PATCH_NO_INDEX;
}

static void patch_finish_action(rex_file_op *file, rex_patch_op *op)
{
    patch_action *action;

    if (op->current_action == PATCH_NO_INDEX)
        return;
    action = patch_action_at(op, op->current_action);
    if (action->kind == PATCH_UPDATE && action->hunk_count == 0U) {
        patch_fail(file, "patch_failed", "empty_update", "update has no hunks");
        return;
    }
    if (action->kind == PATCH_ADD) {
        action->add_count = (rex_u32)(op->added_lines.len / sizeof(patch_line)) - action->add_first;
    }
    op->current_action = PATCH_NO_INDEX;
    op->current_hunk = PATCH_NO_INDEX;
}

static void
patch_hunk_line(rex_file_op *file, rex_patch_op *op, int kind, rex_size off, rex_size len)
{
    if (kind == 0 || kind == 1) {
        if (!patch_append_line(file, &op->old_lines, off, len)
            || !patch_append_line(file, &op->new_lines, off, len))
            return;
    } else if (kind == 2) {
        patch_append_line(file, &op->old_lines, off, len);
    } else {
        if (!patch_append_line(file, &op->new_lines, off, len))
            return;
        patch_append_line(file, &op->added_lines, off, len);
    }
}

static void patch_parse_step(rex_file_op *file, rex_size *budget)
{
    rex_patch_op *op = file->patch;

    while (*budget != 0U && !op->parse_done && !op->terminal) {
        rex_view line;
        rex_view trimmed;

        if (!op->line_ready && !patch_read_line(op)) {
            if (op->parse_phase == PARSE_END) {
                op->parse_done = REX_TRUE;
            } else {
                patch_fail(file, "patch_failed", "invalid_footer", "patch footer is missing");
            }
            return;
        }
        line = patch_line_view(op);
        trimmed = patch_trim_view(line);
        --*budget;

        if (op->parse_phase == PARSE_BEGIN) {
            if (!patch_equal_view(trimmed, "*** Begin Patch")) {
                patch_fail(file, "patch_failed", "invalid_header", "invalid patch header");
                return;
            }
            patch_advance_line(file, op);
            op->parse_phase = PARSE_ENV;
        } else if (op->parse_phase == PARSE_ENV) {
            if (patch_prefix_view(trimmed, "*** Environment ID:")) {
                op->environment = patch_after_prefix(op, trimmed, "*** Environment ID:");
                if (patch_slice_empty(op, op->environment)) {
                    patch_fail(
                        file,
                        "patch_failed",
                        "empty_environment_id",
                        "environment id is empty"
                    );
                    return;
                }
                patch_advance_line(file, op);
            }
            op->parse_phase = PARSE_ACTION;
        } else if (op->parse_phase == PARSE_ACTION) {
            if (patch_equal_view(trimmed, "*** End Patch")) {
                patch_advance_line(file, op);
                op->parse_phase = PARSE_END;
            } else if (patch_prefix_view(trimmed, "*** Add File: ")) {
                patch_slice path = patch_after_prefix(op, trimmed, "*** Add File: ");
                if (patch_slice_empty(op, path) || !patch_start_action(op, PATCH_ADD, path)) {
                    patch_fail(file, "patch_failed", "invalid_action", "invalid add action");
                    return;
                }
                patch_advance_line(file, op);
                op->parse_phase = PARSE_ADD;
            } else if (patch_prefix_view(trimmed, "*** Delete File: ")) {
                patch_slice path = patch_after_prefix(op, trimmed, "*** Delete File: ");
                if (patch_slice_empty(op, path) || !patch_start_action(op, PATCH_DELETE, path)) {
                    patch_fail(file, "patch_failed", "invalid_action", "invalid delete action");
                    return;
                }
                patch_advance_line(file, op);
            } else if (patch_prefix_view(trimmed, "*** Update File: ")) {
                patch_slice path = patch_after_prefix(op, trimmed, "*** Update File: ");
                if (patch_slice_empty(op, path) || !patch_start_action(op, PATCH_UPDATE, path)) {
                    patch_fail(file, "patch_failed", "invalid_action", "invalid update action");
                    return;
                }
                patch_advance_line(file, op);
                op->parse_phase = PARSE_MOVE;
            } else {
                patch_fail(file, "patch_failed", "invalid_action", "invalid patch action");
                return;
            }
        } else if (op->parse_phase == PARSE_MOVE) {
            if (patch_prefix_view(trimmed, "*** Move to: ")) {
                patch_action *action = patch_action_at(op, op->current_action);
                action->move_to = patch_after_prefix(op, trimmed, "*** Move to: ");
                if (patch_slice_empty(op, action->move_to)) {
                    patch_fail(file, "patch_failed", "invalid_action", "invalid move target");
                    return;
                }
                patch_advance_line(file, op);
            }
            op->parse_phase = PARSE_HUNKS;
        } else if (op->parse_phase == PARSE_HUNKS) {
            if (patch_equal_view(trimmed, "*** End Patch")) {
                patch_finish_action(file, op);
                if (op->terminal)
                    return;
                patch_advance_line(file, op);
                op->parse_phase = PARSE_END;
            } else if (patch_structural(trimmed)) {
                patch_finish_action(file, op);
                if (op->terminal)
                    return;
                op->parse_phase = PARSE_ACTION;
            } else {
                patch_slice context = patch_slice_make(0U, 0U);
                if (patch_equal_view(trimmed, "@@")) {
                    patch_advance_line(file, op);
                } else if (patch_prefix_view(trimmed, "@@ ")) {
                    context = patch_after_prefix(op, trimmed, "@@ ");
                    patch_advance_line(file, op);
                } else if (patch_prefix_view(trimmed, "@@")) {
                    patch_fail(file, "patch_failed", "invalid_hunk_header", "invalid hunk header");
                    return;
                }
                if (!patch_start_hunk(op, context)) {
                    patch_fail(file, "patch_failed", "invalid_hunk_header", "cannot add hunk");
                    return;
                }
                op->parse_phase = PARSE_HUNK_BODY;
            }
        } else if (op->parse_phase == PARSE_ADD) {
            if (patch_structural(trimmed)) {
                patch_finish_action(file, op);
                if (op->terminal)
                    return;
                op->parse_phase = PARSE_ACTION;
            } else if (line.len == 0U || line.data[0] != (rex_u8)'+') {
                patch_fail(file, "patch_failed", "invalid_add_line", "invalid added line");
                return;
            } else {
                patch_append_line(file, &op->added_lines, op->line.off + 1U, op->line.len - 1U);
                patch_advance_line(file, op);
            }
        } else if (op->parse_phase == PARSE_HUNK_BODY) {
            if (patch_equal_view(trimmed, "*** End of File")) {
                patch_finish_hunk(op, 1);
                patch_advance_line(file, op);
                op->parse_phase = PARSE_EOF_BLANK;
            } else if (patch_structural(trimmed) || patch_prefix_view(trimmed, "@@")) {
                patch_finish_hunk(op, 0);
                op->parse_phase = PARSE_HUNKS;
            } else if (line.len == 0U) {
                patch_hunk_line(file, op, 0, op->line.off, 0U);
                patch_advance_line(file, op);
            } else if (line.data[0] == (rex_u8)' ') {
                patch_hunk_line(file, op, 1, op->line.off + 1U, op->line.len - 1U);
                patch_advance_line(file, op);
            } else if (line.data[0] == (rex_u8)'-') {
                patch_hunk_line(file, op, 2, op->line.off + 1U, op->line.len - 1U);
                patch_advance_line(file, op);
            } else if (line.data[0] == (rex_u8)'+') {
                patch_hunk_line(file, op, 3, op->line.off + 1U, op->line.len - 1U);
                patch_advance_line(file, op);
            } else {
                patch_fail(file, "patch_failed", "invalid_hunk_line", "invalid hunk line");
                return;
            }
        } else if (op->parse_phase == PARSE_EOF_BLANK) {
            if (trimmed.len == 0U) {
                patch_advance_line(file, op);
            } else {
                op->parse_phase = PARSE_HUNKS;
            }
        } else if (op->parse_phase == PARSE_END) {
            patch_fail(file, "patch_failed", "invalid_footer", "patch footer is not last");
            return;
        }
    }
}

#define PATCH_MAX_PATH_BYTES 4096U

static char *patch_copy_text(rex_view view)
{
    char *text;

    if (view.len == REX_SIZE_MAX)
        return NULL;
    text = (char *)malloc(view.len + 1U);
    if (text == NULL)
        return NULL;
    if (view.len != 0U)
        memcpy(text, view.data, view.len);
    text[view.len] = '\0';
    return text;
}

static char *patch_copy_cstr(const char *value)
{
    rex_view view;

    view.data = (const rex_u8 *)value;
    view.len = strlen(value);
    return patch_copy_text(view);
}

static int patch_absolute_path(const char *path)
{
#if defined(REX_PLATFORM_OS2)
    return path[0] == '/' || path[0] == '\\' || (path[0] != '\0' && path[1] == ':');
#else
    return path[0] == '/';
#endif
}

static char *patch_join_path(const char *base, const char *path)
{
    rex_size base_len = strlen(base);
    rex_size path_len = strlen(path);
    char *joined;

    if (base_len == 0U || patch_absolute_path(path))
        return patch_copy_cstr(path);
    if (base_len > REX_SIZE_MAX - path_len - 2U)
        return NULL;
    joined = (char *)malloc(base_len + path_len + 2U);
    if (joined == NULL)
        return NULL;
    memcpy(joined, base, base_len);
    joined[base_len] = '/';
    memcpy(joined + base_len + 1U, path, path_len + 1U);
    return joined;
}

static char *patch_native_path(rex_file_op *file, patch_slice slice)
{
    rex_patch_op *patch = file->patch;
    rex_view view = patch_view(&patch->text, slice.off, slice.len);
    char *utf8;
    char *native;
    char *joined;

    if (view.len == 0U || view.len > PATCH_MAX_PATH_BYTES
        || memchr(view.data, 0, view.len) != NULL) {
        patch_fail(file, "bad_request", "invalid_action", "invalid patch path");
        return NULL;
    }
    utf8 = patch_copy_text(view);
    if (utf8 == NULL) {
        patch_fail(file, "patch_failed", "internal_error", "patch path allocation failed");
        return NULL;
    }
#if defined(REX_PLATFORM_OS2)
    if (rex_encoding_input(utf8, &native, NULL) != REX_OK) {
        free(utf8);
        patch_fail(
            file,
            "bad_request",
            "unsupported_text_encoding",
            "patch path cannot be represented in the host encoding"
        );
        return NULL;
    }
    free(utf8);
#else
    native = utf8;
#endif
    if (patch->workdir != NULL && patch->workdir[0] != '\0' && !patch_absolute_path(native)) {
        joined = patch_join_path(patch->workdir, native);
        free(native);
        if (joined == NULL) {
            patch_fail(file, "patch_failed", "internal_error", "patch path allocation failed");
            return NULL;
        }
        native = joined;
    }
    return native;
}

static int patch_display_separator(rex_u8 value)
{
#if defined(REX_PLATFORM_OS2)
    return value == (rex_u8)'/' || value == (rex_u8)'\\';
#else
    return value == (rex_u8)'/';
#endif
}

static rex_result patch_normalize_relative(rex_view path, rex_bool clamp_parent, rex_buf *out)
{
    rex_size *starts;
    rex_size at = 0U, count = 0U;
    rex_result result = REX_OK;

    if (path.len > (REX_SIZE_MAX / sizeof(*starts)) - 1U)
        return REX_ERR_NOMEM;
    starts = (rex_size *)malloc((path.len + 1U) * sizeof(*starts));
    if (starts == NULL)
        return REX_ERR_NOMEM;
    while (at < path.len && result == REX_OK) {
        rex_size begin, length;

        while (at < path.len && patch_display_separator(path.data[at]))
            ++at;
        begin = at;
        while (at < path.len && !patch_display_separator(path.data[at]))
            ++at;
        length = at - begin;
        if (length == 0U)
            continue;
        if (length == 1U && path.data[begin] == (rex_u8)'.')
            continue;
        if (length == 2U && path.data[begin] == (rex_u8)'.'
            && path.data[begin + 1U] == (rex_u8)'.') {
            int previous_parent = 0;

            if (count != 0U) {
                rex_size previous = starts[count - 1U];
                previous_parent = out->len - previous == 2U && out->data[previous] == (rex_u8)'.'
                                  && out->data[previous + 1U] == (rex_u8)'.';
            }
            if (count != 0U && !previous_parent) {
                rex_size truncate = starts[--count];
                out->len = truncate == 0U ? 0U : truncate - 1U;
            } else if (!clamp_parent) {
                if (out->len != 0U)
                    result = rex_buf_append_u8(out, (rex_u8)'/', NULL);
                if (result == REX_OK) {
                    starts[count++] = out->len;
                    result = rex_buf_append(out, path.data + begin, length, NULL);
                }
            }
            continue;
        }
        if (out->len != 0U)
            result = rex_buf_append_u8(out, (rex_u8)'/', NULL);
        if (result == REX_OK) {
            starts[count++] = out->len;
            result = rex_buf_append(out, path.data + begin, length, NULL);
        }
    }
    if (result == REX_OK && out->len == 0U && !clamp_parent)
        result = rex_buf_append_u8(out, (rex_u8)'.', NULL);
    free(starts);
    return result;
}

static int patch_absolute_root(rex_view path, rex_size *root_len)
{
#if defined(REX_PLATFORM_OS2)
    if (path.len >= 2U && patch_display_separator(path.data[0])
        && patch_display_separator(path.data[1])) {
        rex_size at = 2U, begin;
        unsigned part;
        for (part = 0U; part < 2U; ++part) {
            while (at < path.len && patch_display_separator(path.data[at]))
                ++at;
            begin = at;
            while (at < path.len && !patch_display_separator(path.data[at]))
                ++at;
            if (at == begin)
                return 0;
        }
        *root_len = at;
        return 1;
    }
    if (path.len >= 3U && path.data[1] == (rex_u8)':' && patch_display_separator(path.data[2])) {
        *root_len = 3U;
        return 1;
    }
#endif
    if (path.len != 0U && patch_display_separator(path.data[0])) {
        *root_len = 1U;
        return 1;
    }
    return 0;
}

static int
patch_absolute_roots_equal(rex_view left, rex_size left_root, rex_view right, rex_size right_root)
{
#if defined(REX_PLATFORM_OS2)
    if (left.len >= 2U && right.len >= 2U && patch_display_separator(left.data[0])
        && patch_display_separator(left.data[1]) && patch_display_separator(right.data[0])
        && patch_display_separator(right.data[1])) {
        rex_size left_at = 2U, right_at = 2U, index;
        unsigned part;
        for (part = 0U; part < 2U; ++part) {
            rex_size left_begin, right_begin, left_len, right_len;
            while (left_at < left_root && patch_display_separator(left.data[left_at]))
                ++left_at;
            while (right_at < right_root && patch_display_separator(right.data[right_at]))
                ++right_at;
            left_begin = left_at;
            right_begin = right_at;
            while (left_at < left_root && !patch_display_separator(left.data[left_at]))
                ++left_at;
            while (right_at < right_root && !patch_display_separator(right.data[right_at]))
                ++right_at;
            left_len = left_at - left_begin;
            right_len = right_at - right_begin;
            if (left_len != right_len)
                return 0;
            for (index = 0U; index < left_len; ++index) {
                rex_u8 a = left.data[left_begin + index];
                rex_u8 b = right.data[right_begin + index];
                if (a >= 'A' && a <= 'Z')
                    a = (rex_u8)(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z')
                    b = (rex_u8)(b - 'A' + 'a');
                if (a != b)
                    return 0;
            }
        }
        return 1;
    }
    if (left_root == 3U && right_root == 3U) {
        rex_u8 a = left.data[0], b = right.data[0];
        if (a >= 'A' && a <= 'Z')
            a = (rex_u8)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = (rex_u8)(b - 'A' + 'a');
        return a == b && left.data[1] == right.data[1];
    }
#else
    (void)left;
    (void)right;
#endif
    return left_root == 1U && right_root == 1U;
}

static rex_result patch_normalize_absolute(rex_view path, rex_size root_len, rex_buf *out)
{
    rex_view remainder;
    rex_result result;
#if defined(REX_PLATFORM_OS2)
    if (path.len >= 2U && patch_display_separator(path.data[0])
        && patch_display_separator(path.data[1])) {
        rex_size at = 2U, begin;
        unsigned part;
        result = rex_buf_append(out, "//", 2U, NULL);
        for (part = 0U; part < 2U && result == REX_OK; ++part) {
            while (at < root_len && patch_display_separator(path.data[at]))
                ++at;
            begin = at;
            while (at < root_len && !patch_display_separator(path.data[at]))
                ++at;
            if (at != begin) {
                if (part != 0U)
                    result = rex_buf_append_u8(out, (rex_u8)'/', NULL);
                if (result == REX_OK)
                    result = rex_buf_append(out, path.data + begin, at - begin, NULL);
            }
        }
        if (result == REX_OK && root_len < path.len)
            result = rex_buf_append_u8(out, (rex_u8)'/', NULL);
    } else if (root_len == 3U) {
        result = rex_buf_append(out, path.data, 2U, NULL);
        if (result == REX_OK)
            result = rex_buf_append_u8(out, (rex_u8)'/', NULL);
    } else
#endif
        result = rex_buf_append_u8(out, (rex_u8)'/', NULL);
    if (result != REX_OK)
        return result;
    remainder.data = path.data + root_len;
    remainder.len = path.len - root_len;
    {
        rex_buf components;
        rex_buf_init(&components);
        result = patch_normalize_relative(remainder, REX_TRUE, &components);
        if (result == REX_OK && components.len != 0U)
            result = rex_buf_append(out, components.data, components.len, NULL);
        rex_buf_free(&components);
    }
    return result;
}

static int patch_next_component(rex_view path, rex_size *at, rex_view *component)
{
    rex_size begin;
    while (*at < path.len && path.data[*at] == (rex_u8)'/')
        ++*at;
    if (*at == path.len)
        return 0;
    begin = *at;
    while (*at < path.len && path.data[*at] != (rex_u8)'/')
        ++*at;
    component->data = path.data + begin;
    component->len = *at - begin;
    return 1;
}

static int patch_display_component_equal(rex_view left, rex_view right)
{
    rex_size index;
    if (left.len != right.len)
        return 0;
    for (index = 0U; index < left.len; ++index) {
        rex_u8 a = left.data[index], b = right.data[index];
#if defined(REX_PLATFORM_OS2)
        if (a >= 'A' && a <= 'Z')
            a = (rex_u8)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = (rex_u8)(b - 'A' + 'a');
#endif
        if (a != b)
            return 0;
    }
    return 1;
}

static rex_result patch_relative_display(rex_view base, rex_view path, rex_buf *out)
{
    rex_buf base_parts, path_parts;
    rex_view base_view, path_view, base_part, path_part;
    rex_size base_root, path_root, base_at = 0U, path_at = 0U;
    rex_result result;

    if (!patch_absolute_root(base, &base_root) || !patch_absolute_root(path, &path_root)
        || !patch_absolute_roots_equal(base, base_root, path, path_root))
        return REX_ERR_UNSUPPORTED;
    rex_buf_init(&base_parts);
    rex_buf_init(&path_parts);
    base_view.data = base.data + base_root;
    base_view.len = base.len - base_root;
    path_view.data = path.data + path_root;
    path_view.len = path.len - path_root;
    result = patch_normalize_relative(base_view, REX_TRUE, &base_parts);
    if (result == REX_OK)
        result = patch_normalize_relative(path_view, REX_TRUE, &path_parts);
    if (result != REX_OK) {
        rex_buf_free(&base_parts);
        rex_buf_free(&path_parts);
        return result;
    }
    base_view.data = base_parts.data;
    base_view.len = base_parts.len;
    path_view.data = path_parts.data;
    path_view.len = path_parts.len;
    while (1) {
        rex_size previous_base = base_at, previous_path = path_at;
        int have_base = patch_next_component(base_view, &base_at, &base_part);
        int have_path = patch_next_component(path_view, &path_at, &path_part);
        if (!have_base || !have_path || !patch_display_component_equal(base_part, path_part)) {
            base_at = previous_base;
            path_at = previous_path;
            break;
        }
    }
    result = REX_OK;
    while (patch_next_component(base_view, &base_at, &base_part)) {
        if (out->len != 0U)
            result = rex_buf_append_u8(out, (rex_u8)'/', NULL);
        if (result == REX_OK)
            result = rex_buf_append(out, "..", 2U, NULL);
        if (result != REX_OK)
            break;
    }
    while (result == REX_OK && patch_next_component(path_view, &path_at, &path_part)) {
        if (out->len != 0U)
            result = rex_buf_append_u8(out, (rex_u8)'/', NULL);
        if (result == REX_OK)
            result = rex_buf_append(out, path_part.data, path_part.len, NULL);
    }
    if (result == REX_OK && out->len == 0U)
        result = rex_buf_append_u8(out, (rex_u8)'.', NULL);
    rex_buf_free(&base_parts);
    rex_buf_free(&path_parts);
    return result;
}

/* Responses use normalized paths relative to the selected workdir whenever
   both paths share a filesystem root. */
static int patch_display_path(rex_file_op *file, patch_slice source, patch_slice *display)
{
    rex_patch_op *patch = file->patch;
    rex_view path = patch_view(&patch->text, source.off, source.len);
    rex_view base;
    rex_buf normalized;
    rex_size path_root = 0U, base_root = 0U;
    rex_size base_len = patch->display_workdir != NULL ? strlen(patch->display_workdir) : 0U;
    rex_result result;
    int has_path_root;
    int has_base_root = 0;
    rex_bool absolute = path.len != 0U
                        && (path.data[0] == (rex_u8)'/'
#if defined(REX_PLATFORM_OS2)
                            || path.data[0] == (rex_u8)'\\'
                            || (path.len > 1U && path.data[1] == (rex_u8)':')
#endif
                        );
    rex_bool relative = absolute ? REX_FALSE : REX_TRUE;

    rex_buf_init(&normalized);
    if (relative)
        result = patch_normalize_relative(path, REX_FALSE, &normalized);
    else {
        has_path_root = patch_absolute_root(path, &path_root);
        base.data = (const rex_u8 *)patch->display_workdir;
        base.len = base_len;
        if (has_path_root && base_len != 0U)
            has_base_root = patch_absolute_root(base, &base_root);
        if (!has_path_root) {
            *display = source;
            rex_buf_free(&normalized);
            return 1;
        }
        result =
            has_base_root ? patch_relative_display(base, path, &normalized) : REX_ERR_UNSUPPORTED;
        if (result == REX_ERR_UNSUPPORTED) {
            rex_buf_clear(&normalized);
            result = patch_normalize_absolute(path, path_root, &normalized);
        }
    }
    if (result == REX_OK) {
        display->off = (rex_u32)patch->text.len;
        display->len = (rex_u32)normalized.len;
        result = rex_buf_append(&patch->text, normalized.data, normalized.len, NULL);
    }
    rex_buf_free(&normalized);
    if (result != REX_OK) {
        patch_fail(file, "patch_failed", "internal_error", "patch display path allocation failed");
        return 0;
    }
    return 1;
}

static int patch_mkdir_one(rex_file_op *file, const char *path)
{
    rex_fs_error error;
    rex_fs_meta meta;
    rex_result result;

    rex_fs_error_clear(&error);
    result = rex_fs_mkdir(path, 0777U, &error);
    if (result == REX_OK)
        return 1;
    if (error.reason == REX_FS_REASON_EXISTS) {
        rex_fs_error_clear(&error);
        if (rex_fs_stat(path, &meta, &error) == REX_OK && meta.kind == REX_FS_KIND_DIRECTORY)
            return 1;
    }
    patch_fail_fs(
        file,
        "file_write_failed",
        "file_write_failed",
        "unable to create patch parent directory",
        &error
    );
    return 0;
}

static int patch_mkdir_parents(rex_file_op *file, const char *path)
{
    char *copy;
    rex_size length;
    rex_size last = REX_SIZE_MAX;
    rex_size start = 0U;
    rex_size index;

    length = strlen(path);
    copy = patch_copy_cstr(path);
    if (copy == NULL) {
        patch_fail(file, "patch_failed", "internal_error", "patch path allocation failed");
        return 0;
    }
    for (index = 0U; index < length; ++index) {
        if (copy[index] == '/' || copy[index] == '\\')
            last = index;
    }
    if (last == REX_SIZE_MAX || last == 0U) {
        free(copy);
        return 1;
    }
#if defined(REX_PLATFORM_OS2)
    if (length >= 2U && copy[1] == ':')
        start = 2U;
#endif
    while (start < last && (copy[start] == '/' || copy[start] == '\\'))
        ++start;
    for (index = start; index < last; ++index) {
        if (copy[index] == '/' || copy[index] == '\\') {
            char separator = copy[index];

            copy[index] = '\0';
            if (!patch_mkdir_one(file, copy)) {
                free(copy);
                return 0;
            }
            copy[index] = separator;
        }
    }
    if (last > start) {
        char separator = copy[last];

        copy[last] = '\0';
        if (!patch_mkdir_one(file, copy)) {
            free(copy);
            return 0;
        }
        copy[last] = separator;
    }
    free(copy);
    return 1;
}

static int patch_open_source(rex_file_op *file)
{
    rex_patch_op *patch = file->patch;
    rex_fs_error error;

    rex_buf_clear(&patch->source);
    rex_buf_clear(&patch->offsets);
    patch->source_count = 0U;
    patch->source_sentinel = REX_FALSE;
    patch->source_done = REX_FALSE;
    patch->index_started = REX_FALSE;
    patch->index_at = 0U;
    memset(&file->text, 0, sizeof(file->text));
    file->text.status = REX_TEXT_INPUT;
    file->input_at = 0U;
    file->input_len = 0U;
    if (file->decoder != NULL && rex_text_codec_reset(file->decoder) != REX_OK) {
        patch_fail(file, "file_read_failed", "file_read_failed", "unable to reset text decoder");
        return 0;
    }
    rex_fs_error_clear(&error);
    if (rex_fs_open_read(patch->native_path, &file->file, &error) != REX_OK) {
        patch_fail_fs(file, "file_read_failed", "file_read_failed", "unable to open file", &error);
        return 0;
    }
    return 1;
}

static void patch_read_step(rex_file_op *file, rex_size *budget)
{
    rex_patch_op *patch = file->patch;

    while (*budget != 0U && !file->terminal) {
        if (file->input_at < file->input_len) {
            rex_size length = file->input_len - file->input_at;

            if (length > *budget)
                length = *budget;
            if ((rex_u64)patch->source.len + length > PATCH_MAX_FILE_BYTES) {
                patch_fail(
                    file,
                    "patch_limit_exceeded",
                    "patch_limit_exceeded",
                    "patch file exceeds the size limit"
                );
                return;
            }
            if (rex_buf_append(&patch->source, file->input + file->input_at, length, NULL)
                != REX_OK) {
                patch_fail(
                    file,
                    "patch_failed",
                    "internal_error",
                    "patch source allocation failed"
                );
                return;
            }
            file->input_at += length;
            *budget -= length;
            ++file->progress;
            continue;
        }
        if (file->text.finished)
            break;
        file_text_read(file, budget);
        if (file->terminal)
            return;
        if (file->text.invalid) {
            patch_fail(
                file,
                "file_decode_failed",
                "decode",
                "file is not valid in the requested encoding"
            );
            return;
        }
    }
    if (file->text.finished) {
        if (!file_close(file, "read"))
            return;
        if (!file_text_reset(file))
            return;
        patch->source_done = REX_TRUE;
        patch->phase = PATCH_PHASE_INDEX;
    }
}

static void patch_index_step(rex_file_op *file, rex_size *budget)
{
    rex_patch_op *patch = file->patch;

    if (!patch->index_started) {
        rex_u32 zero = 0U;

        rex_buf_clear(&patch->offsets);
        if (rex_buf_append(&patch->offsets, &zero, sizeof(zero), NULL) != REX_OK) {
            patch_fail(file, "patch_failed", "internal_error", "patch index allocation failed");
            return;
        }
        patch->index_started = REX_TRUE;
    }
    while (*budget != 0U && patch->index_at < patch->source.len) {
        rex_size chunk = patch->source.len - patch->index_at;
        rex_size index;

        if (chunk > *budget)
            chunk = *budget;
        for (index = 0U; index < chunk; ++index) {
            if (patch->source.data[patch->index_at + index] == (rex_u8)'\n') {
                rex_u32 next = (rex_u32)(patch->index_at + index + 1U);
                if (rex_buf_append(&patch->offsets, &next, sizeof(next), NULL) != REX_OK) {
                    patch_fail(
                        file,
                        "patch_failed",
                        "internal_error",
                        "patch index allocation failed"
                    );
                    return;
                }
            }
        }
        patch->index_at += chunk;
        *budget -= chunk;
        ++file->progress;
    }
    if (patch->index_at < patch->source.len)
        return;
    if (patch->source.len != 0U) {
        rex_u32 end = (rex_u32)patch->source.len;
        if (rex_buf_append(&patch->offsets, &end, sizeof(end), NULL) != REX_OK) {
            patch_fail(file, "patch_failed", "internal_error", "patch index allocation failed");
            return;
        }
    }
    patch->source_count = (rex_u32)(patch->offsets.len / sizeof(rex_u32)) - 1U;
    patch->source_sentinel =
        patch->source.len != 0U && patch->source.data[patch->source.len - 1U] == (rex_u8)'\n';
    patch->line_ending = "\n";
    {
        rex_size index;
        for (index = 0U; index < patch->source.len; ++index) {
            if (patch->source.data[index] == (rex_u8)'\n') {
                if (index != 0U && patch->source.data[index - 1U] == (rex_u8)'\r')
                    patch->line_ending = "\r\n";
                break;
            }
        }
    }
    patch->match.phase = MATCH_IDLE;
    patch->match.hunk_at = 0U;
    patch->match.frontier = 0U;
    patch->span_count = 0U;
    patch->phase = PATCH_PHASE_MATCH;
}

static int patch_source_line(rex_patch_op *op, rex_u32 index, rex_view *view)
{
    const rex_u32 *offsets = (const rex_u32 *)op->offsets.data;
    rex_u32 start;
    rex_u32 end;

    if (index >= op->source_count)
        return 0;
    start = offsets[index];
    end = offsets[index + 1U];
    if (end > start && op->source.data[end - 1U] == (rex_u8)'\n')
        --end;
    if (end > start && op->source.data[end - 1U] == (rex_u8)'\r')
        --end;
    view->data = op->source.data + start;
    view->len = end - start;
    return 1;
}

static rex_view patch_pattern_line(rex_patch_op *op, const rex_buf *array, rex_u32 index)
{
    const patch_line *line = patch_line_at(array, index);

    return patch_view(&op->text, line->off, line->len);
}

static int patch_match_line(rex_view left, rex_view right, unsigned mode)
{
    if (mode == 0U)
        return left.len == right.len
               && (left.len == 0U || memcmp(left.data, right.data, left.len) == 0);
    if (mode == 1U) {
        while (left.len != 0U && patch_ws(left.data[left.len - 1U]))
            --left.len;
        while (right.len != 0U && patch_ws(right.data[right.len - 1U]))
            --right.len;
    } else {
        left = patch_trim_view(left);
        right = patch_trim_view(right);
    }
    return left.len == right.len
           && (left.len == 0U || memcmp(left.data, right.data, left.len) == 0);
}

static rex_u32 patch_content_lines(rex_patch_op *op)
{
    return op->source_count - (op->source_sentinel ? 1U : 0U);
}

static void patch_match_span(rex_patch_op *op, rex_u32 begin, rex_u32 end, int consume)
{
    patch_span *span = patch_span_at(op, op->match.hunk_at);

    span->begin = begin;
    span->end = end;
    span->consume_context = consume ? REX_TRUE : REX_FALSE;
    ++op->match.hunk_at;
    op->match.frontier = consume ? begin + 1U : end;
    op->match.phase = MATCH_IDLE;
}

/* Build one KMP prefix table per whitespace-matching mode. Each comparison
   consumes step budget, including fallback comparisons. */
static int patch_match_prepare(rex_file_op *file, const patch_hunk *hunk)
{
    rex_patch_op *patch = file->patch;
    rex_size bytes = (rex_size)hunk->old_count * sizeof(rex_u32);
    rex_u32 *prefix;

    if (hunk->old_count == 0U)
        return 1;
    if (bytes / sizeof(rex_u32) != hunk->old_count
        || rex_buf_reserve(&patch->prefix, bytes, NULL) != REX_OK) {
        patch_fail(file, "patch_failed", "internal_error", "patch matcher allocation failed");
        return 0;
    }
    patch->prefix.len = bytes;
    prefix = (rex_u32 *)patch->prefix.data;
    prefix[0] = 0U;
    patch->match.prefix_at = 1U;
    patch->match.verify = 0U;
    patch->match.phase = MATCH_PREFIX;
    return 1;
}

static void patch_match_step(rex_file_op *file, rex_size *budget)
{
    rex_patch_op *patch = file->patch;
    patch_action *action = patch_action_at(patch, patch->action_index);
    patch_match_state *match = &patch->match;

    while (*budget != 0U && !file->terminal) {
        patch_hunk *hunk;
        rex_view line;
        rex_view pattern;
        rex_u32 content;

        if (match->phase == MATCH_IDLE) {
            if (match->hunk_at >= action->hunk_count) {
                patch->phase = PATCH_PHASE_BUILD_OUTPUT;
                return;
            }
            hunk = patch_hunk_at(patch, action->hunk_first + match->hunk_at);
            match->mode = 0U;
            match->candidate = match->frontier;
            match->start = match->frontier;
            match->verify = 0U;
            match->span.begin = match->span.end = match->frontier;
            match->span.consume_context = REX_FALSE;
            match->phase = hunk->context.len != 0U ? MATCH_SEEK_CONTEXT : MATCH_SCAN;
            if (hunk->context.len == 0U && hunk->old_count != 0U && !hunk->eof) {
                if (hunk->old_count > patch_content_lines(patch)) {
                    patch_fail(file, "patch_failed", "hunk_not_found", "patch hunk was not found");
                    return;
                }
                if (!patch_match_prepare(file, hunk))
                    return;
            }
            continue;
        }
        hunk = patch_hunk_at(patch, action->hunk_first + match->hunk_at);
        content = patch_content_lines(patch);

        if (match->phase == MATCH_SEEK_CONTEXT) {
            if (!patch_source_line(patch, match->candidate, &line)) {
                ++match->mode;
                match->candidate = match->frontier;
                --*budget;
                ++file->progress;
                if (match->mode > 2U) {
                    patch_fail(
                        file,
                        "patch_failed",
                        "context_not_found",
                        "patch context was not found"
                    );
                    return;
                }
                continue;
            }
            pattern = patch_view(&patch->text, hunk->context.off, hunk->context.len);
            if (patch_match_line(line, pattern, match->mode)) {
                match->start = match->candidate;
                match->mode = 0U;
                match->verify = 0U;
                match->phase = MATCH_SCAN;
                if (hunk->old_count != 0U && !hunk->eof) {
                    match->scan_at = match->start;
                    if (!patch_match_prepare(file, hunk))
                        return;
                }
            } else {
                ++match->candidate;
            }
            --*budget;
            ++file->progress;
            continue;
        }

        if (match->phase == MATCH_SCAN) {
            if (hunk->old_count > content) {
                patch_fail(file, "patch_failed", "hunk_not_found", "patch hunk was not found");
                return;
            }
            if (hunk->old_count == 0U) {
                rex_u32 begin = content;

                if (hunk->context.len != 0U && !hunk->eof)
                    begin = match->start;
                patch_match_span(patch, begin, begin, hunk->context.len != 0U && !hunk->eof);
                continue;
            }
            if (hunk->eof) {
                match->phase = MATCH_EOF;
                match->mode = 0U;
                match->verify = 0U;
                match->limit = 0U;
                match->candidate = content - hunk->old_count;
                continue;
            }
            if (!patch_source_line(patch, match->scan_at, &line)) {
                ++match->mode;
                if (match->mode > 2U) {
                    patch_fail(file, "patch_failed", "hunk_not_found", "patch hunk was not found");
                    return;
                }
                if (!patch_match_prepare(file, hunk))
                    return;
                --*budget;
                ++file->progress;
                continue;
            }
            pattern = patch_pattern_line(patch, &patch->old_lines, hunk->old_first + match->verify);
            {
                rex_u32 *prefix = (rex_u32 *)patch->prefix.data;
                if (patch_match_line(line, pattern, match->mode)) {
                    ++match->scan_at;
                    ++match->verify;
                    if (match->verify == hunk->old_count)
                        patch_match_span(
                            patch,
                            match->scan_at - hunk->old_count,
                            match->scan_at,
                            0
                        );
                } else if (match->verify != 0U)
                    match->verify = prefix[match->verify - 1U];
                else
                    ++match->scan_at;
            }
            --*budget;
            ++file->progress;
            continue;
        }

        if (match->phase == MATCH_PREFIX) {
            rex_u32 *prefix = (rex_u32 *)patch->prefix.data;

            if (match->prefix_at >= hunk->old_count) {
                match->scan_at = match->start;
                match->verify = 0U;
                match->phase = MATCH_SCAN;
                continue;
            }
            line = patch_pattern_line(patch, &patch->old_lines, hunk->old_first + match->prefix_at);
            pattern = patch_pattern_line(patch, &patch->old_lines, hunk->old_first + match->verify);
            if (patch_match_line(line, pattern, match->mode)) {
                ++match->verify;
                prefix[match->prefix_at] = match->verify;
                ++match->prefix_at;
            } else if (match->verify != 0U)
                match->verify = prefix[match->verify - 1U];
            else {
                prefix[match->prefix_at] = 0U;
                ++match->prefix_at;
            }
            --*budget;
            ++file->progress;
            continue;
        }

        if (match->phase == MATCH_EOF) {
            rex_bool have_sentinel_variant = patch->source_sentinel && hunk->old_count > 1U
                                             && patch_pattern_line(
                                                    patch,
                                                    &patch->old_lines,
                                                    hunk->old_first + hunk->old_count - 1U
                                                )
                                                        .len
                                                    == 0U;
            rex_u32 candidate = match->limit == 0U ? content - hunk->old_count
                                                   : patch->source_count - hunk->old_count;

            if (match->limit == 0U && (hunk->old_count > content || match->start > candidate)) {
                if (!have_sentinel_variant) {
                    patch_fail(
                        file,
                        "patch_failed",
                        "hunk_not_found",
                        "patch end-of-file hunk was not found"
                    );
                    return;
                }
                ++match->limit;
                match->mode = 0U;
                match->verify = 0U;
                continue;
            }
            if (match->limit == 1U && !have_sentinel_variant) {
                patch_fail(
                    file,
                    "patch_failed",
                    "hunk_not_found",
                    "patch end-of-file hunk was not found"
                );
                return;
            }
            if (match->verify == 0U)
                match->candidate = candidate;
            if (match->verify >= hunk->old_count) {
                patch_match_span(patch, candidate, candidate + hunk->old_count, 0);
                continue;
            }
            if (!patch_source_line(patch, candidate + match->verify, &line)) {
                patch_fail(file, "patch_failed", "hunk_not_found", "patch hunk was not found");
                return;
            }
            pattern = patch_pattern_line(patch, &patch->old_lines, hunk->old_first + match->verify);
            if (patch_match_line(line, pattern, match->mode)) {
                ++match->verify;
            } else {
                ++match->mode;
                match->verify = 0U;
                if (match->mode > 2U) {
                    if (match->limit == 0U && have_sentinel_variant) {
                        match->limit = 1U;
                        match->mode = 0U;
                    } else {
                        patch_fail(
                            file,
                            "patch_failed",
                            "hunk_not_found",
                            "patch end-of-file hunk was not found"
                        );
                        return;
                    }
                }
            }
            --*budget;
            ++file->progress;
            continue;
        }
    }
}

static void patch_emit_line(rex_file_op *file, rex_view line, rex_size *budget)
{
    rex_patch_op *patch = file->patch;
    rex_size ending = strlen(patch->line_ending);
    rex_size cost = line.len + ending;

    if (cost == 0U)
        cost = 1U;
    if ((rex_u64)patch->output.len + cost > PATCH_MAX_OUTPUT_BYTES) {
        patch_fail(
            file,
            "patch_limit_exceeded",
            "patch_limit_exceeded",
            "patched file exceeds the size limit"
        );
        return;
    }
    if (rex_buf_append(&patch->output, line.data, line.len, NULL) != REX_OK
        || rex_buf_append(&patch->output, patch->line_ending, ending, NULL) != REX_OK) {
        patch_fail(file, "patch_failed", "internal_error", "patch output allocation failed");
        return;
    }
    ++patch->out_lines;
    patch->out_last_empty = line.len == 0U ? REX_TRUE : REX_FALSE;
    if (cost >= *budget)
        *budget = 0U;
    else
        *budget -= cost;
    ++file->progress;
}

static void patch_emit_source_line(rex_file_op *file, rex_u32 index, rex_size *budget)
{
    rex_view line;

    if (!patch_source_line(file->patch, index, &line)) {
        patch_fail(file, "patch_failed", "internal_error", "patch source line missing");
        return;
    }
    patch_emit_line(file, line, budget);
}

static void
patch_emit_patch_line(rex_file_op *file, const rex_buf *array, rex_u32 index, rex_size *budget)
{
    patch_emit_line(file, patch_pattern_line(file->patch, array, index), budget);
}

static void patch_finish_output(rex_file_op *file)
{
    rex_patch_op *patch = file->patch;
    rex_size ending = strlen(patch->line_ending);

    if (patch->out_lines == 0U) {
        if (rex_buf_append(&patch->output, patch->line_ending, ending, NULL) != REX_OK) {
            patch_fail(file, "patch_failed", "internal_error", "patch output allocation failed");
            return;
        }
    } else if (patch->out_lines > 1U && patch->out_last_empty) {
        if (patch->output.len >= ending)
            patch->output.len -= ending;
    }
    patch->build_done = REX_TRUE;
    patch->phase = PATCH_PHASE_OPEN_OUTPUT;
}

static void patch_build_step(rex_file_op *file, rex_size *budget)
{
    rex_patch_op *patch = file->patch;
    patch_action *action = patch_action_at(patch, patch->action_index);

    if (!patch->build_started) {
        rex_buf_clear(&patch->output);
        patch->output_at = 0U;
        patch->output_final = REX_FALSE;
        patch->output_opened = REX_FALSE;
        patch->build_done = REX_FALSE;
        patch->build_hunk = 0U;
        patch->build_stage = 0U;
        patch->build_emit = 0U;
        patch->build_line = 0U;
        patch->build_line_end = 0U;
        patch->out_lines = 0U;
        patch->out_last_empty = REX_FALSE;
        patch->build_started = REX_TRUE;
        if (action->kind == PATCH_ADD) {
            patch->build_stage = 4U;
            patch->build_line = action->add_first;
            patch->build_line_end = action->add_first + action->add_count;
        }
    }
    while (*budget != 0U && !patch->build_done && !file->terminal) {
        if (patch->build_stage == 0U) {
            if (patch->build_hunk >= action->hunk_count) {
                patch->build_stage = 3U;
                continue;
            }
            {
                patch_span *span = patch_span_at(patch, patch->build_hunk);

                if (patch->build_emit < span->begin) {
                    patch_emit_source_line(file, (rex_u32)patch->build_emit, budget);
                    ++patch->build_emit;
                    continue;
                }
                {
                    patch_hunk *hunk = patch_hunk_at(patch, action->hunk_first + patch->build_hunk);
                    patch->build_line = hunk->new_first;
                    patch->build_line_end = hunk->new_first + hunk->new_count;
                    patch->build_stage = 1U;
                }
            }
        } else if (patch->build_stage == 1U) {
            patch_span *span = patch_span_at(patch, patch->build_hunk);

            if (patch->build_line < patch->build_line_end) {
                patch_emit_patch_line(file, &patch->new_lines, patch->build_line, budget);
                ++patch->build_line;
                continue;
            }
            if (span->consume_context) {
                patch->build_stage = 2U;
            } else {
                patch->build_emit = span->end;
                ++patch->build_hunk;
                patch->build_stage = 0U;
            }
        } else if (patch->build_stage == 2U) {
            patch_span *span = patch_span_at(patch, patch->build_hunk);

            patch_emit_source_line(file, span->begin, budget);
            patch->build_emit = (rex_size)span->begin + 1U;
            ++patch->build_hunk;
            patch->build_stage = 0U;
        } else if (patch->build_stage == 3U) {
            if (patch->build_emit < patch->source_count) {
                patch_emit_source_line(file, (rex_u32)patch->build_emit, budget);
                ++patch->build_emit;
                continue;
            }
            patch_finish_output(file);
        } else {
            if (patch->build_line < patch->build_line_end) {
                patch_emit_patch_line(file, &patch->added_lines, patch->build_line, budget);
                ++patch->build_line;
                continue;
            }
            patch_finish_output(file);
        }
    }
}

static int patch_same_path(const char *left, const char *right)
{
    return left != NULL && right != NULL && rex_fs_name_equal(left, right);
}

static void patch_open_output(rex_file_op *file)
{
    rex_patch_op *patch = file->patch;
    patch_action *action = patch_action_at(patch, patch->action_index);
    const char *target = patch->native_path;
    rex_fs_error error;

    if (action->kind == PATCH_UPDATE && action->move_to.len != 0U) {
        target = patch->native_dest;
        if (!patch_mkdir_parents(file, target))
            return;
    } else if (action->kind == PATCH_ADD) {
        if (!patch_mkdir_parents(file, target))
            return;
    }
    rex_fs_error_clear(&error);
    if (rex_fs_open_write(target, &file->file, &error) != REX_OK) {
        patch_fail_fs(
            file,
            "file_write_failed",
            "file_write_failed",
            "unable to open file",
            &error
        );
        return;
    }
    if (!file_text_reset(file))
        return;
    patch->output_opened = REX_TRUE;
    patch->phase = PATCH_PHASE_WRITE_OUTPUT;
}

static void patch_write_step(rex_file_op *file, rex_size *budget)
{
    rex_patch_op *patch = file->patch;
    patch_action *action = patch_action_at(patch, patch->action_index);

    while (*budget != 0U && !file->terminal) {
        rex_size used = 0U;

        if (patch->output_at < patch->output.len) {
            file_text_write(
                file,
                patch->output.data + patch->output_at,
                patch->output.len - patch->output_at,
                &used,
                REX_FALSE,
                budget
            );
            if (file->terminal)
                return;
            patch->output_at += used;
            ++file->progress;
            if (used == 0U)
                return;
            continue;
        }
        if (!patch->output_final) {
            file_text_write(file, NULL, 0U, &used, REX_TRUE, budget);
            if (file->terminal)
                return;
            ++file->progress;
            if (file_text_write_finished(file))
                patch->output_final = REX_TRUE;
            else
                return;
            continue;
        }
        if (!file_close(file, "write"))
            return;
        if (action->kind == PATCH_UPDATE && action->move_to.len != 0U
            && !patch_same_path(patch->native_path, patch->native_dest)) {
            rex_fs_error error;

            rex_fs_error_clear(&error);
            if (rex_fs_unlink(patch->native_path, &error) != REX_OK) {
                patch_fail_fs(
                    file,
                    "file_write_failed",
                    "file_write_failed",
                    "unable to remove moved file",
                    &error
                );
                return;
            }
        }
        patch->phase = PATCH_PHASE_FINISH_ACTION;
        return;
    }
}

static void patch_append_summary(rex_file_op *file)
{
    rex_patch_op *patch = file->patch;
    patch_action *action = patch_action_at(patch, patch->action_index);
    patch_slice requested =
        action->kind == PATCH_UPDATE && action->move_to.len != 0U ? action->move_to : action->path;
    patch_slice display;
    const char *prefix =
        action->kind == PATCH_ADD ? "A " : (action->kind == PATCH_DELETE ? "D " : "M ");
    char newline = '\n';

    if (!patch_display_path(file, requested, &display))
        return;

    if (patch->summary.len != 0U && rex_buf_append(&patch->summary, &newline, 1U, NULL) != REX_OK) {
        patch_fail(file, "patch_failed", "internal_error", "patch summary allocation failed");
        return;
    }
    if (rex_buf_append(&patch->summary, prefix, 2U, NULL) != REX_OK
        || rex_buf_append(&patch->summary, patch->text.data + display.off, display.len, NULL)
               != REX_OK
        || rex_buf_append(&patch->updated, &display, sizeof(display), NULL) != REX_OK) {
        patch_fail(file, "patch_failed", "internal_error", "patch summary allocation failed");
    }
}

static void patch_free_paths(rex_patch_op *patch)
{
    free(patch->native_path);
    free(patch->native_dest);
    patch->native_path = NULL;
    patch->native_dest = NULL;
}

static void patch_begin_action(rex_file_op *file)
{
    rex_patch_op *patch = file->patch;
    patch_action *action = patch_action_at(patch, patch->action_index);

    patch_free_paths(patch);
    rex_buf_clear(&patch->source);
    rex_buf_clear(&patch->offsets);
    patch->source_count = 0U;
    patch->source_sentinel = REX_FALSE;
    patch->source_done = REX_FALSE;
    patch->index_started = REX_FALSE;
    patch->index_at = 0U;
    patch->span_count = 0U;
    patch->match.hunk_at = 0U;
    patch->match.frontier = 0U;
    patch->match.phase = MATCH_IDLE;
    rex_buf_clear(&patch->spans);
    if (action->kind == PATCH_UPDATE && action->hunk_count != 0U) {
        rex_size bytes = (rex_size)action->hunk_count * sizeof(patch_span);

        if (rex_buf_reserve(&patch->spans, bytes, NULL) != REX_OK) {
            patch_fail(file, "patch_failed", "internal_error", "patch span allocation failed");
            return;
        }
        memset(patch->spans.data, 0, bytes);
        patch->spans.len = bytes;
    }
    patch->build_started = REX_FALSE;
    patch->native_path = patch_native_path(file, action->path);
    if (patch->native_path == NULL)
        return;
    if (action->kind == PATCH_DELETE) {
        rex_fs_error error;

        rex_fs_error_clear(&error);
        if (rex_fs_unlink(patch->native_path, &error) != REX_OK) {
            patch_fail_fs(
                file,
                "file_write_failed",
                "file_write_failed",
                "unable to delete file",
                &error
            );
            return;
        }
        patch_append_summary(file);
        if (file->terminal)
            return;
        ++patch->action_index;
        patch->phase = PATCH_PHASE_NEXT_ACTION;
        return;
    }
    if (action->kind == PATCH_ADD) {
        patch->phase = PATCH_PHASE_BUILD_OUTPUT;
        return;
    }
    if (action->move_to.len != 0U) {
        patch->native_dest = patch_native_path(file, action->move_to);
        if (patch->native_dest == NULL)
            return;
    }
    if (!patch_open_source(file))
        return;
    patch->phase = PATCH_PHASE_READ;
}

static void patch_next_action(rex_file_op *file)
{
    rex_patch_op *patch = file->patch;

    if (patch->action_index >= (rex_u32)(patch->actions.len / sizeof(patch_action))) {
        rex_size count = patch->updated.len / sizeof(patch_slice);
        rex_size index;

        rex_buf_clear(&patch->updated_strings);
        for (index = 0U; index < count; ++index) {
            patch_slice *slice = (patch_slice *)(patch->updated.data + index * sizeof(patch_slice));
            rex_str value;

            value.data = (char *)(patch->text.data + slice->off);
            value.len = slice->len;
            if (rex_buf_append(&patch->updated_strings, &value, sizeof(value), NULL) != REX_OK) {
                patch_fail(
                    file,
                    "patch_failed",
                    "internal_error",
                    "patch result allocation failed"
                );
                return;
            }
        }
        rex_buf_clear(&patch->response);
        if (rex_buf_append(&patch->response, "Success. Updated the following files:\n", 38U, NULL)
                != REX_OK
            || rex_buf_append(&patch->response, patch->summary.data, patch->summary.len, NULL)
                   != REX_OK
            || rex_buf_append(&patch->response, "\n", 1U, NULL) != REX_OK) {
            patch_fail(file, "patch_failed", "internal_error", "patch result allocation failed");
            return;
        }
        patch->result.output.data = (char *)patch->response.data;
        patch->result.output.len = patch->response.len;
        patch->result.updated_paths.items = patch->updated_strings.data;
        patch->result.updated_paths.count = count;
        patch->result.has_environment_id = patch->environment.len != 0U ? REX_TRUE : REX_FALSE;
        if (patch->result.has_environment_id) {
            patch->result.environment_id.data = (char *)(patch->text.data + patch->environment.off);
            patch->result.environment_id.len = patch->environment.len;
        }
        patch->terminal = REX_TRUE;
        file->terminal = REX_TRUE;
        patch->phase = PATCH_PHASE_DONE;
        return;
    }
    patch_begin_action(file);
}

static void patch_finish_action_op(rex_file_op *file)
{
    rex_patch_op *patch = file->patch;

    patch_append_summary(file);
    if (file->terminal)
        return;
    patch_free_paths(patch);
    ++patch->action_index;
    patch->phase = PATCH_PHASE_NEXT_ACTION;
}

void patch_step(rex_file_op *file, rex_size *budget)
{
    rex_patch_op *patch = file->patch;

    if (patch == NULL || file->terminal)
        return;
    if (patch->phase == PATCH_PHASE_PARSE) {
        patch_parse_step(file, budget);
        if (patch->parse_done)
            patch->phase = PATCH_PHASE_NEXT_ACTION;
    } else if (patch->phase == PATCH_PHASE_NEXT_ACTION) {
        patch_next_action(file);
    } else if (patch->phase == PATCH_PHASE_READ) {
        patch_read_step(file, budget);
    } else if (patch->phase == PATCH_PHASE_INDEX) {
        patch_index_step(file, budget);
    } else if (patch->phase == PATCH_PHASE_MATCH) {
        patch_match_step(file, budget);
    } else if (patch->phase == PATCH_PHASE_BUILD_OUTPUT) {
        patch_build_step(file, budget);
    } else if (patch->phase == PATCH_PHASE_OPEN_OUTPUT) {
        patch_open_output(file);
    } else if (patch->phase == PATCH_PHASE_WRITE_OUTPUT) {
        patch_write_step(file, budget);
    } else if (patch->phase == PATCH_PHASE_FINISH_ACTION) {
        patch_finish_action_op(file);
    }
}

rex_result rex_file_op_patch_open(
    rex_file_op **out,
    const rex_wire_PatchApplyRequest *request,
    const char *workdir,
    rex_size max_envelope_bytes,
    rex_bool allow_apply_patch,
    rex_error *err
)
{
    rex_file_op *file;
    rex_patch_op *patch;
    rex_size limit = PATCH_MAX_INPUT_BYTES;
    rex_result result;

    if (out == NULL || request == NULL)
        return REX_ERR_INVALID;
    *out = NULL;
    file = (rex_file_op *)calloc(1U, sizeof(*file));
    patch = (rex_patch_op *)calloc(1U, sizeof(*patch));
    if (file == NULL || patch == NULL) {
        free(file);
        free(patch);
        rex_error_set(err, REX_ERR_NOMEM, "patch operation allocation failed");
        return REX_ERR_NOMEM;
    }
    rex_buf_init(&patch->text);
    rex_buf_init(&patch->old_lines);
    rex_buf_init(&patch->new_lines);
    rex_buf_init(&patch->added_lines);
    rex_buf_init(&patch->hunks);
    rex_buf_init(&patch->actions);
    rex_buf_init(&patch->spans);
    rex_buf_init(&patch->source);
    rex_buf_init(&patch->offsets);
    rex_buf_init(&patch->prefix);
    rex_buf_init(&patch->output);
    rex_buf_init(&patch->summary);
    rex_buf_init(&patch->response);
    rex_buf_init(&patch->updated);
    rex_buf_init(&patch->updated_strings);
    patch->current_action = PATCH_NO_INDEX;
    patch->current_hunk = PATCH_NO_INDEX;
    patch->parse_phase = PARSE_BEGIN;
    patch->phase = PATCH_PHASE_PARSE;
    patch->line_ending = "\n";
    file->kind = FILE_PATCH;
    file->phase = FILE_PHASE_PATCH;
    file->patch = patch;
    file->text.status = REX_TEXT_INPUT;

    if (!allow_apply_patch) {
        patch_fail(file, "patch_disabled", NULL, "apply_patch is disabled");
        *out = file;
        return REX_OK;
    }
    if (max_envelope_bytes > 64U && max_envelope_bytes - 64U < limit)
        limit = max_envelope_bytes - 64U;
    if (request->patch.len > limit) {
        patch_fail(
            file,
            "patch_limit_exceeded",
            "patch_limit_exceeded",
            "patch input exceeds the size limit"
        );
        *out = file;
        return REX_OK;
    }
    if (request->patch.len != 0U
        && !rex_utf8_valid((const rex_u8 *)request->patch.data, request->patch.len)) {
        patch_fail(file, "patch_failed", "invalid_action", "patch is not valid UTF-8");
        *out = file;
        return REX_OK;
    }
    if (request->patch.len != 0U
        && rex_buf_append(&patch->text, request->patch.data, request->patch.len, NULL) != REX_OK) {
        patch_free(file);
        free(file);
        rex_error_set(err, REX_ERR_NOMEM, "patch allocation failed");
        return REX_ERR_NOMEM;
    }
    if (request->has_workdir && request->workdir.len != 0U) {
        rex_view workdir_view;
        char *utf8;

        workdir_view.data = (const rex_u8 *)request->workdir.data;
        workdir_view.len = request->workdir.len;
        if (request->workdir.data == NULL
            || memchr(request->workdir.data, 0, request->workdir.len) != NULL) {
            patch_fail(file, "bad_request", "invalid_action", "invalid patch workdir");
            *out = file;
            return REX_OK;
        }
        patch->display_workdir = patch_copy_text(workdir_view);
        if (patch->display_workdir == NULL) {
            patch_free(file);
            free(file);
            rex_error_set(err, REX_ERR_NOMEM, "patch workdir display allocation failed");
            return REX_ERR_NOMEM;
        }
        utf8 = patch_copy_text(workdir_view);

        if (utf8 == NULL) {
            patch_free(file);
            free(file);
            rex_error_set(err, REX_ERR_NOMEM, "patch workdir allocation failed");
            return REX_ERR_NOMEM;
        }
#if defined(REX_PLATFORM_OS2)
        {
            char *native = NULL;

            if (rex_encoding_input(utf8, &native, NULL) != REX_OK) {
                free(utf8);
                patch_fail(
                    file,
                    "bad_request",
                    "unsupported_text_encoding",
                    "patch workdir cannot be represented in the host encoding"
                );
                *out = file;
                return REX_OK;
            }
            free(utf8);
            patch->workdir = native;
        }
#else
        patch->workdir = utf8;
#endif
    } else {
        patch->workdir = patch_copy_cstr(workdir != NULL ? workdir : "");
        if (patch->workdir == NULL) {
            patch_free(file);
            free(file);
            rex_error_set(err, REX_ERR_NOMEM, "patch workdir allocation failed");
            return REX_ERR_NOMEM;
        }
        if (rex_utf8_valid((const rex_u8 *)patch->workdir, strlen(patch->workdir))) {
            patch->display_workdir = patch_copy_cstr(patch->workdir);
            if (patch->display_workdir == NULL) {
                patch_free(file);
                free(file);
                rex_error_set(err, REX_ERR_NOMEM, "patch workdir display allocation failed");
                return REX_ERR_NOMEM;
            }
        }
    }
    if (request->has_encoding) {
        rex_str label;

        rex_view encoding_view;

        encoding_view.data = (const rex_u8 *)request->encoding.data;
        encoding_view.len = request->encoding.len;
        if (request->encoding.len != 0U
            && (request->encoding.data == NULL
                || memchr(request->encoding.data, 0, request->encoding.len) != NULL)) {
            rex_str invalid_label;

            invalid_label.data = request->encoding.data;
            invalid_label.len = request->encoding.len;
            patch_fail_encoding(file, invalid_label);
            *out = file;
            return REX_OK;
        }
        patch->encoding_label = patch_copy_text(encoding_view);
        if (patch->encoding_label == NULL) {
            patch_free(file);
            free(file);
            rex_error_set(err, REX_ERR_NOMEM, "patch encoding allocation failed");
            return REX_ERR_NOMEM;
        }
        label.data = patch->encoding_label;
        label.len = strlen(patch->encoding_label);
        result = rex_text_codec_open(&file->decoder, label, REX_FALSE, NULL);
        if (result == REX_OK)
            result = rex_text_codec_open(&file->encoder, label, REX_TRUE, NULL);
        if (result == REX_ERR_UNSUPPORTED) {
            patch_fail_encoding(file, label);
        } else if (result != REX_OK) {
            patch_fail(file, "patch_failed", "internal_error", "text converter creation failed");
        }
    }
    *out = file;
    return REX_OK;
}

void patch_free(rex_file_op *file)
{
    rex_patch_op *patch;

    if (file == NULL)
        return;
    patch = file->patch;
    if (patch == NULL)
        return;
    file->patch = NULL;
    rex_text_codec_free(file->decoder);
    rex_text_codec_free(file->encoder);
    file->decoder = NULL;
    file->encoder = NULL;
    rex_buf_free(&patch->text);
    rex_buf_free(&patch->old_lines);
    rex_buf_free(&patch->new_lines);
    rex_buf_free(&patch->added_lines);
    rex_buf_free(&patch->hunks);
    rex_buf_free(&patch->actions);
    rex_buf_free(&patch->spans);
    rex_buf_free(&patch->source);
    rex_buf_free(&patch->offsets);
    rex_buf_free(&patch->prefix);
    rex_buf_free(&patch->output);
    rex_buf_free(&patch->summary);
    rex_buf_free(&patch->response);
    rex_buf_free(&patch->updated);
    rex_buf_free(&patch->updated_strings);
    patch_free_paths(patch);
    free(patch->workdir);
    free(patch->display_workdir);
    free(patch->encoding_label);
    free(patch);
}

const rex_wire_PatchApplyResponse *rex_file_op_patch_result(const rex_file_op *file)
{
    if (file == NULL || file->patch == NULL)
        return NULL;
    return &file->patch->result;
}

static rex_result patch_put_uvarint(rex_buf *out, rex_u64 value, rex_error *err)
{
    rex_u8 buffer[10];
    rex_size count = 0U;

    do {
        rex_u8 byte = (rex_u8)(value & 0x7fU);

        value >>= 7U;
        if (value != 0U)
            byte |= 0x80U;
        buffer[count++] = byte;
    } while (value != 0U);
    return rex_buf_append(out, buffer, count, err);
}

static rex_result patch_detail_string(rex_buf *out, const char *key, rex_view value, rex_error *err)
{
    rex_size key_len = strlen(key);
    rex_result result;

    result = patch_put_uvarint(out, (rex_u64)key_len, err);
    if (result == REX_OK)
        result = rex_buf_append(out, key, key_len, err);
    if (result == REX_OK)
        result = rex_buf_append_u8(out, 5U, err);
    if (result == REX_OK)
        result = patch_put_uvarint(out, (rex_u64)value.len, err);
    if (result == REX_OK)
        result = rex_buf_append(out, value.data, value.len, err);
    return result;
}

rex_result patch_build_error_details(const rex_file_op *file, rex_buf *details, rex_error *err)
{
    const rex_patch_op *patch = file != NULL ? file->patch : NULL;
    rex_size count = 0U;
    rex_result result;

    rex_buf_init(details);
    if (patch == NULL)
        return REX_OK;
    if (file->failure.reason != NULL)
        ++count;
    if (file->failure.encoding != NULL)
        ++count;
    if (patch->updated.len != 0U)
        ++count;
    if (count == 0U)
        return REX_OK;
    result = patch_put_uvarint(details, (rex_u64)count, err);
    if (result == REX_OK && file->failure.reason != NULL) {
        rex_view value;

        value.data = (const rex_u8 *)file->failure.reason;
        value.len = strlen(file->failure.reason);
        result = patch_detail_string(details, "reason", value, err);
    }
    if (result == REX_OK && file->failure.encoding != NULL) {
        rex_view value;

        value.data = (const rex_u8 *)file->failure.encoding;
        value.len = strlen(file->failure.encoding);
        result = patch_detail_string(details, "encoding", value, err);
    }
    if (result == REX_OK && patch->updated.len != 0U) {
        rex_buf payload;
        rex_size paths = patch->updated.len / sizeof(patch_slice);
        rex_size index;

        rex_buf_init(&payload);
        result = patch_put_uvarint(&payload, (rex_u64)paths, err);
        for (index = 0U; result == REX_OK && index < paths; ++index) {
            patch_slice *slice = (patch_slice *)(patch->updated.data + index * sizeof(patch_slice));

            result = rex_buf_append_u8(&payload, 5U, err);
            if (result == REX_OK)
                result = patch_put_uvarint(&payload, (rex_u64)slice->len, err);
            if (result == REX_OK)
                result = rex_buf_append(&payload, patch->text.data + slice->off, slice->len, err);
        }
        if (result == REX_OK) {
            rex_size key_len = strlen("updated_paths");

            result = patch_put_uvarint(details, (rex_u64)key_len, err);
            if (result == REX_OK)
                result = rex_buf_append(details, "updated_paths", key_len, err);
            if (result == REX_OK)
                result = rex_buf_append_u8(details, 7U, err);
            if (result == REX_OK)
                result = patch_put_uvarint(details, (rex_u64)payload.len, err);
            if (result == REX_OK)
                result = rex_buf_append(details, payload.data, payload.len, err);
        }
        rex_buf_free(&payload);
    }
    if (result != REX_OK)
        rex_buf_free(details);
    return result;
}
