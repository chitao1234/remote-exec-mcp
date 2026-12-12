#include "rex/rex_transfer.h"
#include "rex/rex_transfer_test.h"
#include "rex/rex_text.h"
#include "rex/rex_utf8.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_envelope.h"
#include "rex/rex_fs.h"
#include "rex/rex_log.h"
#include "rex/rex_wire.h"

#if defined(REX_PLATFORM_OS2)
#include "rex/rex_encoding.h"
#endif

#define RT_CHUNK_BYTES (64U * 1024U)
#define RT_MAX_ROOTS 64U
#define RT_MAX_DEPTH 64U
#define RT_MAX_WARNINGS 32U
#define RT_MAX_EXCLUDES 64U
#define RT_PLAN_BYTES (64U * 1024U)
#define RT_WINDOW_MARGIN 64U
#define RT_EXPORT_STEPS_PER_FLUSH 32U
#define RT_IMPORT_REMOVE_ITEMS_PER_STEP 32U

#if defined(REX_PORT_TEST)
static int test_terminal_kind;

void rex_transfer_test_fail_terminal(rex_message_kind kind)
{
    test_terminal_kind = (int)kind;
}

void rex_transfer_test_reset(void)
{
    test_terminal_kind = 0;
}

static int test_terminal_failure(rex_message_kind kind)
{
    if (test_terminal_kind != (int)kind)
        return 0;
    test_terminal_kind = 0;
    return 1;
}
#endif

typedef enum {
    RT_PHASE_WAIT_ACCEPT = 0,
    RT_PHASE_STREAM,
    RT_PHASE_FINISHING,
    RT_PHASE_DONE,
    RT_PHASE_UNSENDABLE
} rt_phase;

typedef enum {
    RT_OUTCOME_NONE = 0,
    RT_OUTCOME_COMPLETE,
    RT_OUTCOME_FAILED,
    RT_OUTCOME_ABORTED
} rt_outcome;

typedef enum {
    RT_SIDE_EXPORT = 0,
    RT_SIDE_IMPORT
} rt_side;

typedef enum {
    RT_AFTER_NONE = 0,
    RT_AFTER_DIR_END,
    RT_AFTER_DIR_PUSH,
    RT_AFTER_FILE_OPEN,
    RT_AFTER_FILE_END,
    RT_AFTER_SYMLINK_END
} rt_after_send;

typedef struct {
    char *source_path_utf8;
    rex_fs_kind kind;
} rt_export_root;

typedef struct {
    int started;
    int committed;
    char *path_utf8;
} rt_import_root;

typedef struct {
    char *local_path;
    char *name_utf8;
    char *name_local;
    union {
        rt_export_root export;
        rt_import_root import;
    } side;
} rt_root;

typedef struct {
    rex_fs_dir *dir;
    rex_size path_len;
    rex_size rel_len;
    unsigned root_index;
    rex_u64 canonical_hash;
} rt_dir_frame;

typedef struct {
    const char *code;
    const char *message;
} rt_warning;

typedef struct {
    char *path;
    rex_u32 mode;
} rt_dir_mode;

typedef struct {
    rex_fs_dir *dir;
    char *path;
} rt_remove_frame;

typedef struct {
    char *source_endpoint_id;
    unsigned root_plan_count;
    rex_wire_TransferSymlinkMode symlink_mode;
    unsigned next_root;
    int root_node_pending;
    unsigned pending_root;
    unsigned depth;
    rt_dir_frame frames[RT_MAX_DEPTH];
    rex_fs_file *file;
    char *chunk;
    rex_u64 file_size;
    rex_u64 file_sent;
    char *excludes[RT_MAX_EXCLUDES];
    unsigned exclude_count;
} rt_export_state;

typedef struct {
    char *destination_local;
    int destination_existed;
    int destination_changed;
    rex_wire_TransferOverwrite overwrite;
    rex_wire_TransferMode dest_mode;
    int create_parent;
    unsigned current_root;
    int current_root_set;
    rex_fs_file *file;
    rex_u64 current_written;
    rex_wire_EntryKind current_kind;
    int current_has_mode;
    rex_u32 current_mode;
    rt_dir_mode *dir_modes;
    unsigned dir_mode_count;
    unsigned dir_mode_capacity;
    rt_remove_frame *remove_frames;
    unsigned remove_depth;
    unsigned remove_capacity;
    int remove_active;
} rt_import_state;

struct rex_transfer {
    rex_transfer_io io;
    rex_u32 stream_id;
    rex_u16 protocol_minor;
    rt_side side;
    rt_phase phase;
    rt_after_send after_send;
    rt_outcome outcome;
    rex_transfer_limits limits;
    rex_arena arena;
    rex_time deadline;

    union {
        rt_export_state export;
        rt_import_state import;
    } work;
    rt_root roots[RT_MAX_ROOTS];
    unsigned root_count;
    char *root_plan[RT_MAX_ROOTS];

    char *path_buf;
    char *rel_buf;
    rex_size path_cap;
    char *tmp_path;

    rex_u64 entries;
    rex_u64 files;
    rex_u64 dirs;
    rex_u64 bytes;

    rt_warning warnings[RT_MAX_WARNINGS];
    unsigned warning_count;
    unsigned warning_omitted;

    int pending_active;
    rex_message_kind pending_kind;
    const void *pending_data;
    rex_size pending_len;
    rex_buf pending_body;
    rex_result terminal_error;

#if defined(REX_PLATFORM_OS2)
    rex_encoding *encoding;
#endif
};

static int rt_receives_input(const rex_transfer *transfer)
{
    /* A queued success can still be replaced by the peer's failure or the
       request timeout until that terminal frame has actually been sent. */
    return transfer->phase == RT_PHASE_WAIT_ACCEPT || transfer->phase == RT_PHASE_STREAM
           || (transfer->phase == RT_PHASE_FINISHING && transfer->outcome == RT_OUTCOME_COMPLETE);
}

static rex_str rt_str(const char *value)
{
    rex_str text;

    text.data = (char *)value;
    text.len = strlen(value);
    return text;
}

static char *rt_alloc(rex_transfer *transfer, rex_size size)
{
    /* Arena allocations also hold struct arrays, so keep them maximally
       aligned rather than only byte-aligned. */
    return (char *)rex_arena_alloc(&transfer->arena, size, 8U, NULL);
}

static void rt_set_deadline(rex_transfer *transfer, rex_time now)
{
    if (transfer->limits.request_timeout_ms != 0U)
        transfer->deadline =
            rex_time_add(now, rex_duration_ms(transfer->limits.request_timeout_ms));
}

static int rt_path_absolute(const char *path)
{
#if defined(REX_PLATFORM_OS2)
    if (path[0] == '\\')
        return 1;
    return path[0] != '\0' && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
#else
    return path[0] == '/';
#endif
}

static char rt_separator(void)
{
#if defined(REX_PLATFORM_OS2)
    return '\\';
#else
    return '/';
#endif
}

static int rt_is_separator(char value)
{
    return value == '/'
#if defined(REX_PLATFORM_OS2)
           || value == '\\'
#endif
        ;
}

static int rt_path_append_exceeds_limit(
    rex_size base_len,
    rex_size separator_len,
    rex_size part_len,
    rex_u64 limit
)
{
    rex_u64 length = (rex_u64)base_len;

    if (length > limit || (rex_u64)separator_len > limit - length)
        return 1;
    length += (rex_u64)separator_len;
    return (rex_u64)part_len > limit - length;
}

/* Trim trailing separators without turning a root or drive root into an
   empty path. Transfer paths use the same lexical form as host paths. */
static void rt_trim_trailing_separators(char *path)
{
    rex_size len;

    if (path == NULL)
        return;
    len = strlen(path);
    while (len > 1U && rt_is_separator(path[len - 1U])) {
#if defined(REX_PLATFORM_OS2)
        if (len == 3U && path[1] == ':' && rt_is_separator(path[2]))
            break;
#endif
        --len;
    }
    path[len] = '\0';
}

/* Resolve the lexical parent, keeping an OS/2 drive root as `C:\` rather
   than the invalid `C:`. */
static rex_bool rt_parent_path(const char *path, char *out, rex_size capacity)
{
    rex_size len;
    rex_size index;
    char *slash = NULL;

    if (path == NULL || out == NULL)
        return REX_FALSE;
    len = strlen(path);
    if (len + 1U > capacity)
        return REX_FALSE;
    memcpy(out, path, len + 1U);
    rt_trim_trailing_separators(out);
    len = strlen(out);
#if defined(REX_PLATFORM_OS2)
    if (len == 3U && out[1] == ':' && rt_is_separator(out[2]))
        return REX_TRUE;
#endif
    for (index = len; index > 0U; --index) {
        if (rt_is_separator(out[index - 1U])) {
            slash = out + index - 1U;
            break;
        }
    }
    if (slash == NULL)
        return REX_FALSE;
    if (slash == out) {
        out[1] = '\0';
        return REX_TRUE;
    }
    *slash = '\0';
#if defined(REX_PLATFORM_OS2)
    if (out[1] == ':' && out[2] == '\0') {
        out[2] = rt_separator();
        out[3] = '\0';
    }
#endif
    return REX_TRUE;
}

static const char *rt_leaf(const char *path, rex_size *length)
{
    const char *leaf;
    rex_size len;

    len = strlen(path);
    while (len > 1U && rt_is_separator(path[len - 1U]))
        --len;
    leaf = path;
    if (len != 0U)
        leaf = path + len;
    while (leaf > path && !rt_is_separator(leaf[-1]))
        --leaf;
    *length = (rex_size)((path + len) - leaf);
    return leaf;
}

static rex_result rt_operation_failure(
    rex_transfer *transfer,
    rex_result result,
    const char *code,
    const char *phase,
    const char *path,
    const rex_fs_error *cause
);

static rex_result
rt_convert_from_local(rex_transfer *transfer, const char *local, char **out, rex_error *err)
{
    REX_UNUSED(transfer);
    *out = NULL;
#if defined(REX_PLATFORM_OS2)
    {
        rex_buf carry;
        rex_buf text;
        rex_bool fallback = REX_FALSE;
        rex_result result;

        rex_buf_init(&carry);
        rex_buf_init(&text);
        result = rex_encoding_output(
            transfer->encoding,
            local,
            strlen(local),
            &carry,
            &text,
            REX_TRUE,
            &fallback,
            err
        );
        if (result == REX_OK && (fallback || !rex_utf8_valid(text.data, text.len))) {
            rex_error_set(err, REX_ERR_INVALID, "transfer path is not valid UTF-8");
            result = REX_ERR_INVALID;
        }
        if (result == REX_OK) {
            *out = (char *)malloc(text.len + 1U);
            if (*out == NULL) {
                rex_error_set(err, REX_ERR_NOMEM, "transfer path allocation failed");
                result = REX_ERR_NOMEM;
            } else {
                memcpy(*out, text.data, text.len);
                (*out)[text.len] = '\0';
            }
        }
        rex_buf_free(&carry);
        rex_buf_free(&text);
        return result;
    }
#else
    if (!rex_utf8_valid((const rex_u8 *)local, strlen(local))) {
        rex_error_set(err, REX_ERR_INVALID, "transfer path is not valid UTF-8");
        return REX_ERR_INVALID;
    }
    *out = (char *)malloc(strlen(local) + 1U);
    if (*out == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "transfer path allocation failed");
        return REX_ERR_NOMEM;
    }
    strcpy(*out, local);
    return REX_OK;
#endif
}

static rex_result
rt_convert_to_local(rex_transfer *transfer, const char *text, char **out, rex_error *err)
{
    REX_UNUSED(transfer);
    *out = NULL;
    if (!rex_utf8_valid((const rex_u8 *)text, strlen(text))) {
        rex_error_set(err, REX_ERR_INVALID, "transfer path is not valid UTF-8");
        return REX_ERR_INVALID;
    }
#if defined(REX_PLATFORM_OS2)
    return rex_encoding_input(text, out, err);
#else
    *out = (char *)malloc(strlen(text) + 1U);
    if (*out == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "transfer path allocation failed");
        return REX_ERR_NOMEM;
    }
    strcpy(*out, text);
    return REX_OK;
#endif
}

/* Conversion errors are classified before a caller can replace them with a
   generic name error. No scratch text is needed: result and phase are facts. */
static rex_result
rt_local_to_utf8(rex_transfer *transfer, const char *local, char **out, rex_error *err)
{
    rex_result result = rt_convert_from_local(transfer, local, out, err);
    if (result != REX_OK)
        return rt_operation_failure(
            transfer,
            result,
            transfer->side == RT_SIDE_EXPORT ? "transfer_source_unsupported"
                                             : "transfer_destination_unsupported",
            "filename_encoding",
            NULL,
            NULL
        );
    return REX_OK;
}

static rex_result
rt_utf8_to_local(rex_transfer *transfer, const char *text, char **out, rex_error *err)
{
    rex_result result = rt_convert_to_local(transfer, text, out, err);
    if (result != REX_OK)
        return rt_operation_failure(
            transfer,
            result,
            transfer->side == RT_SIDE_EXPORT ? "transfer_source_unsupported"
                                             : "transfer_destination_unsupported",
            "filename_encoding",
            text,
            NULL
        );
    return REX_OK;
}

static int rt_component_valid(const char *name, int is_root_name)
{
    rex_size length = strlen(name);
    rex_size index;

    if (length == 0U || length > 255U)
        return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;
    if (strchr(name, '/') != NULL)
        return 0;
#if defined(REX_PLATFORM_OS2)
    if (strchr(name, '\\') != NULL)
        return 0;
    for (index = 0U; index < length; ++index) {
        char value = name[index];
        if (value < 32 || strchr("\\<>:\"|?*", value) != NULL)
            return 0;
    }
    if (name[length - 1U] == '.' || name[length - 1U] == ' ')
        return 0;
#else
    REX_UNUSED(index);
#endif
    REX_UNUSED(is_root_name);
    return 1;
}

static int rt_reserved_name(const char *name)
{
#if defined(REX_PLATFORM_OS2)
    char stem[5];
    rex_size index = 0U;

    while (name[index] != '\0' && name[index] != '.' && index < 4U) {
        char value = name[index];
        if (value >= 'a' && value <= 'z')
            value = (char)(value - 'a' + 'A');
        stem[index] = value;
        ++index;
    }
    stem[index] = '\0';
    if (strcmp(stem, "CON") == 0 || strcmp(stem, "PRN") == 0 || strcmp(stem, "AUX") == 0
        || strcmp(stem, "NUL") == 0)
        return 1;
    if (index == 4U && (strncmp(stem, "COM", 3U) == 0 || strncmp(stem, "LPT", 3U) == 0)
        && stem[3] >= '1' && stem[3] <= '9' && (name[index] == '\0' || name[index] == '.'))
        return 1;
#else
    REX_UNUSED(name);
#endif
    return 0;
}

/* Callers supply static warning texts; only bounded references are retained. */
static void rt_warn(rex_transfer *transfer, const char *code, const char *message)
{
    if (transfer->warning_count < RT_MAX_WARNINGS) {
        transfer->warnings[transfer->warning_count].code = code;
        transfer->warnings[transfer->warning_count].message = message;
        ++transfer->warning_count;
    } else if (transfer->warning_omitted != (unsigned)-1) {
        ++transfer->warning_omitted;
    }
}

/* Closing always consumes the handle, including on an error. */
static rex_result rt_close_file(rex_transfer *transfer, rex_fs_error *err)
{
    rex_fs_file *file;
    if (transfer->side == RT_SIDE_EXPORT) {
        file = transfer->work.export.file;
        transfer->work.export.file = NULL;
    } else {
        file = transfer->work.import.file;
        transfer->work.import.file = NULL;
    }
    return rex_fs_close_file(file, err);
}

/* Secondary cleanup failures must not replace the original transfer error. */
static void rt_cleanup_dir(rex_transfer *transfer, rex_fs_dir *dir)
{
    rex_fs_error error;
    rex_result result = rex_fs_close_dir(dir, &error);

    if (result != REX_OK) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_WARN, "transfer", "cleanup directory close failed");
        rex_log_uint(&log, "stream", transfer->stream_id);
        rex_log_int(&log, "native", error.native);
        rex_log_result(&log, result);
        rex_log_flush(&log);
    }
}

static void rt_close_dirs(rex_transfer *transfer)
{
    if (transfer->side != RT_SIDE_EXPORT)
        return;
    while (transfer->work.export.depth > 0U) {
        --transfer->work.export.depth;
        if (transfer->work.export.frames[transfer->work.export.depth].dir != NULL)
            rt_cleanup_dir(transfer, transfer->work.export.frames[transfer->work.export.depth].dir);
        transfer->work.export.frames[transfer->work.export.depth].dir = NULL;
    }
}

static void rt_import_remove_clear(rex_transfer *transfer)
{
    rt_import_state *state;

    if (transfer->side != RT_SIDE_IMPORT)
        return;
    state = &transfer->work.import;
    while (state->remove_depth > 0U) {
        rt_remove_frame *frame;

        --state->remove_depth;
        frame = &state->remove_frames[state->remove_depth];
        if (frame->dir != NULL)
            rt_cleanup_dir(transfer, frame->dir);
        frame->dir = NULL;
        free(frame->path);
        frame->path = NULL;
    }
    free(state->remove_frames);
    state->remove_frames = NULL;
    state->remove_capacity = 0U;
    state->remove_active = 0;
}

static rex_result rt_import_remove_reserve(rex_transfer *transfer, unsigned required)
{
    rt_import_state *state = &transfer->work.import;
    unsigned capacity = state->remove_capacity;
    rt_remove_frame *frames;
    rex_size bytes;

    if (required <= capacity)
        return REX_OK;
    if (capacity == 0U)
        capacity = 8U;
    while (capacity < required) {
        if (capacity > (unsigned)-1 / 2U) {
            capacity = required;
            break;
        }
        capacity *= 2U;
    }
    bytes = (rex_size)capacity * sizeof(rt_remove_frame);
    if (capacity != 0U && bytes / sizeof(rt_remove_frame) != (rex_size)capacity)
        return REX_ERR_NOMEM;
    frames = (rt_remove_frame *)realloc(state->remove_frames, bytes);
    if (frames == NULL)
        return REX_ERR_NOMEM;
    state->remove_frames = frames;
    state->remove_capacity = capacity;
    return REX_OK;
}

static void rt_queue_raw(rex_transfer *transfer, const void *data, rex_size len)
{
    transfer->pending_active = 1;
    transfer->pending_kind = REX_MSG_RAW_DATA;
    transfer->pending_data = data;
    transfer->pending_len = len;
}

/* Views exist only while encoding. Paths and completion markers stay owned
   by roots; terminal construction allocates no duplicate result ledger. */
typedef struct {
    rex_str committed[RT_MAX_ROOTS];
    rex_wire_TransferWarning warnings[RT_MAX_WARNINGS + 1U];
    char omitted[96];
} rt_snapshot;

static void rt_import_apply_modes(rex_transfer *transfer);

static void
rt_build_snapshot(rex_transfer *transfer, rex_wire_TransferComplete *complete, rt_snapshot *view)
{
    unsigned index;
    complete->committed_roots.items = view->committed;
    complete->committed_roots.count = 0U;
    if (transfer->side == RT_SIDE_IMPORT) {
        for (index = 0U; index < transfer->root_count; ++index) {
            if (transfer->roots[index].side.import.committed)
                view->committed[complete->committed_roots.count++] =
                    rt_str(transfer->roots[index].side.import.path_utf8);
        }
    }
    complete->warnings.items = view->warnings;
    complete->warnings.count = transfer->warning_count;
    for (index = 0U; index < transfer->warning_count; ++index) {
        view->warnings[index].code = rt_str(transfer->warnings[index].code);
        view->warnings[index].message = rt_str(transfer->warnings[index].message);
    }
    if (transfer->warning_omitted != 0U) {
        rex_text text;
        rex_text_init(&text, view->omitted, sizeof(view->omitted));
        (void)rex_text_append(&text, "Omitted ");
        (void)rex_text_append_ulong(&text, (unsigned long)transfer->warning_omitted);
        (void)rex_text_append(&text, " additional transfer warnings.");
        view->warnings[index].code = rt_str("transfer_warnings_omitted");
        view->warnings[index].message = rt_str(view->omitted);
        ++complete->warnings.count;
    }
}

static void
rt_import_partial(rex_transfer *transfer, rex_wire_TransferComplete *partial, rt_snapshot *view)
{
    memset(partial, 0, sizeof(*partial));
    partial->entries = transfer->entries;
    partial->files = transfer->files;
    partial->directories = transfer->dirs;
    partial->bytes = transfer->bytes;
    partial->destination_state = transfer->work.import.destination_changed
                                     ? REX_WIRE_DESTINATION_STATE_PARTIAL
                                     : REX_WIRE_DESTINATION_STATE_UNCHANGED;
    rt_build_snapshot(transfer, partial, view);
}

static const char *rt_fs_kind(rex_fs_reason reason)
{
    switch (reason) {
    case REX_FS_REASON_NOT_FOUND:
        return "not_found";
    case REX_FS_REASON_EXISTS:
        return "already_exists";
    case REX_FS_REASON_DENIED:
        return "permission_denied";
    case REX_FS_REASON_NOT_DIRECTORY:
        return "not_a_directory";
    case REX_FS_REASON_IS_DIRECTORY:
        return "is_a_directory";
    case REX_FS_REASON_NAME_TOO_LONG:
        return "invalid_input";
    case REX_FS_REASON_NO_SPACE:
        return "storage_full";
    case REX_FS_REASON_UNSUPPORTED:
        return "unsupported";
    case REX_FS_REASON_INVALID:
        return "invalid_input";
    case REX_FS_REASON_NOMEM:
        return "out_of_memory";
    default:
        return "other";
    }
}

static const char *rt_fs_reason_text(rex_fs_reason reason)
{
    switch (reason) {
    case REX_FS_REASON_NOT_FOUND:
        return "path was not found";
    case REX_FS_REASON_EXISTS:
        return "path already exists";
    case REX_FS_REASON_DENIED:
        return "permission denied";
    case REX_FS_REASON_NOT_DIRECTORY:
        return "path is not a directory";
    case REX_FS_REASON_IS_DIRECTORY:
        return "path is a directory";
    case REX_FS_REASON_NAME_TOO_LONG:
        return "path name is too long";
    case REX_FS_REASON_NO_SPACE:
        return "no space left on the destination";
    case REX_FS_REASON_UNSUPPORTED:
        return "path is not supported";
    case REX_FS_REASON_INVALID:
        return "path is invalid";
    case REX_FS_REASON_NOMEM:
        return "out of memory";
    default:
        return "filesystem operation failed";
    }
}

static const char *rt_failure_phase_text(const char *phase)
{
    if (phase == NULL)
        return "transfer operation";
    if (strcmp(phase, "destination_resolve") == 0)
        return "could not resolve the destination path";
    if (strcmp(phase, "destination_open") == 0)
        return "could not open the destination";
    if (strcmp(phase, "destination_mkdir") == 0)
        return "could not create the destination directory";
    if (strcmp(phase, "destination_stat") == 0)
        return "could not inspect the destination";
    if (strcmp(phase, "source_stat") == 0)
        return "could not inspect the source";
    if (strcmp(phase, "source_read") == 0)
        return "could not read the source";
    if (strcmp(phase, "source_close_directory") == 0)
        return "could not close the source directory";
    if (strcmp(phase, "filename_encoding") == 0)
        return "the path cannot be represented in the host encoding";
    return phase;
}

/* Keep transfer error classification aligned with the Rust and C++ daemons:
   source ENOENT is source_missing, destination EEXIST is destination_exists,
   invalid/unsupported path inputs keep the caller's specific code, and other
   filesystem failures are internal errors with native context attached. */
static const char *
rt_failure_code(const rex_transfer *transfer, const char *code, const rex_fs_error *cause)
{
    if (cause == NULL)
        return code != NULL ? code : "internal_error";
    switch (cause->reason) {
    case REX_FS_REASON_NOT_FOUND:
        return transfer->side == RT_SIDE_EXPORT ? "transfer_source_missing" : "internal_error";
    case REX_FS_REASON_EXISTS:
        return "transfer_destination_exists";
    case REX_FS_REASON_INVALID:
    case REX_FS_REASON_NAME_TOO_LONG:
    case REX_FS_REASON_UNSUPPORTED:
        return code != NULL ? code : "internal_error";
    default:
        return "internal_error";
    }
}

static void rt_log_failure(
    rex_transfer *transfer,
    rex_log_level level,
    const char *code,
    const char *message,
    const char *phase,
    const char *path,
    const rex_fs_error *cause
)
{
    rex_log_line line;

    if (transfer == NULL)
        return;
    rex_log_begin(&line, level, "transfer", "transfer failed");
    rex_log_uint(&line, "stream", transfer->stream_id);
    rex_log_str(&line, "side", transfer->side == RT_SIDE_EXPORT ? "source" : "destination");
    if (code != NULL)
        rex_log_str(&line, "code", code);
    if (message != NULL)
        rex_log_str(&line, "message", message);
    if (phase != NULL)
        rex_log_str(&line, "phase", phase);
    if (path != NULL)
        rex_log_str(&line, "path", path);
    if (cause != NULL) {
        rex_log_str(&line, "reason", rt_fs_kind(cause->reason));
        rex_log_uint(&line, "os_code", (unsigned long)cause->native);
    }
    rex_log_flush(&line);
}

static const char *rt_native_domain(const rex_fs_error *cause)
{
    if (cause == NULL || cause->native == 0)
        return NULL;
    return cause->domain == REX_FS_NATIVE_OS2 ? "os2" : "errno";
}

static void rt_detail_log_failure(const char *key)
{
    rex_log_line log;

    rex_log_begin(&log, REX_LOG_WARN, "transfer", "detail append failed");
    rex_log_str(&log, "key", key);
    rex_log_flush(&log);
}

/* A small, bounded extension map for error-only facts. The supplied buffer is
   stack storage; check capacity before writes so it can never be reallocated. */
static void rt_detail_string(rex_buf *details, const char *key, const char *value)
{
    rex_size key_len = strlen(key), length = strlen(value);
    rex_size needed = rex_uvarint_size(key_len) + key_len + 1U + rex_uvarint_size(length) + length;
    if (needed > details->cap - details->len)
        return;
    rex_uvarint_write(details, key_len, NULL);
    if (rex_buf_append(details, key, key_len, NULL) != REX_OK
        || rex_buf_append_u8(details, 5U /* string extension */, NULL) != REX_OK) {
        rt_detail_log_failure(key);
        return;
    }
    rex_uvarint_write(details, length, NULL);
    if (rex_buf_append(details, value, length, NULL) != REX_OK) {
        rt_detail_log_failure(key);
        return;
    }
    ++details->data[0];
}

static void rt_error_details(
    rex_transfer *transfer,
    rex_wire_ErrorReply *error,
    const char *phase,
    const char *reason,
    const char *path,
    const rex_fs_error *cause,
    rex_u8 *storage,
    rex_size capacity
)
{
    rex_buf details;
    const char *domain = rt_native_domain(cause);
    details.base = details.data = storage;
    details.cap = capacity;
    details.len = 1U;
    storage[0] = 0U;
    rt_detail_string(&details, "phase", phase);
    rt_detail_string(&details, "reason", reason);
    rt_detail_string(&details, "side", transfer->side == RT_SIDE_EXPORT ? "source" : "destination");
    if (domain != NULL)
        rt_detail_string(&details, "native_error_domain", domain);
    if (path != NULL && rex_utf8_valid((const rex_u8 *)path, strlen(path))) {
        /* Very long paths may be omitted; never emit invalid UTF-8 or truncate
           a native pathname into a different, apparently complete path. */
        rt_detail_string(&details, "path", path);
    }
    error->details.data = details.data;
    error->details.len = details.len;
    error->has_operation = REX_TRUE;
    error->operation = rt_str("transfer");
}

static void
rt_set_system(rex_wire_SystemContext *system, const rex_fs_error *cause, const char *kind)
{
    memset(system, 0, sizeof(*system));
    system->kind = rt_str(cause != NULL ? rt_fs_kind(cause->reason) : kind);
    system->has_os_code = cause != NULL && cause->native != 0;
    if (system->has_os_code)
        system->os_code = cause->native;
}

static rex_result rt_encode_error(rex_transfer *transfer, const rex_wire_ErrorReply *error)
{
    rex_size size = rex_wire_ErrorReply_size(error, transfer->protocol_minor);
    rex_u64 limit = transfer->limits.max_envelope_bytes != 0U ? transfer->limits.max_envelope_bytes
                                                              : REX_MAX_MESSAGE_BYTES;
    if ((rex_u64)size + 10U > limit)
        return REX_ERR_INVALID;
#if defined(REX_PORT_TEST)
    if (test_terminal_failure(REX_MSG_ERROR))
        return REX_ERR_NOMEM;
#endif
    return rex_wire_ErrorReply_write(
        &transfer->pending_body,
        error,
        transfer->protocol_minor,
        NULL
    );
}

static void rt_finish_error(rex_transfer *transfer, rex_wire_ErrorReply *error, int with_partial)
{
    rt_snapshot view;
    rex_result result;
    if (transfer->outcome == RT_OUTCOME_FAILED || transfer->phase == RT_PHASE_DONE
        || transfer->phase == RT_PHASE_UNSENDABLE)
        return;
    /* Preserve the main error before cleanup; cleanup diagnostics stay local. */
    result = rt_close_file(transfer, NULL);
    if (result != REX_OK) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_WARN, "transfer", "cleanup close failed");
        rex_log_uint(&log, "stream", transfer->stream_id);
        rex_log_result(&log, result);
        rex_log_flush(&log);
    }
    if (transfer->side == RT_SIDE_IMPORT) {
        rt_import_remove_clear(transfer);
        rt_import_apply_modes(transfer);
    } else {
        rt_close_dirs(transfer);
    }
    transfer->pending_active = 0;
    transfer->pending_data = NULL;
    transfer->pending_len = 0U;
    transfer->after_send = RT_AFTER_NONE;
    transfer->outcome = RT_OUTCOME_FAILED;
    transfer->phase = RT_PHASE_FINISHING;
    if (with_partial && transfer->side == RT_SIDE_IMPORT) {
        rex_wire_TransferComplete partial;
        if (result != REX_OK)
            rt_warn(
                transfer,
                "transfer_cleanup_failed",
                "Failed to close a transfer destination file during cleanup."
            );
        rt_import_partial(transfer, &partial, &view);
        error->has_transfer_result = REX_TRUE;
        error->transfer_result.outcome.kind = REX_WIRE_TRANSFER_OUTCOME_KIND_SNAPSHOT;
        error->transfer_result.outcome.value.as_snapshot = partial;
    }
    rex_buf_clear(&transfer->pending_body);
    result = rt_encode_error(transfer, error);
    if (result != REX_OK) {
        transfer->terminal_error = result;
        transfer->phase = RT_PHASE_UNSENDABLE;
        return;
    }
    transfer->pending_active = 1;
    transfer->pending_kind = REX_MSG_ERROR;
    transfer->pending_len = transfer->pending_body.len;
}

static void rt_fail(
    rex_transfer *transfer,
    const char *kind,
    const char *code,
    const char *message,
    int with_partial
)
{
    rex_wire_ErrorReply error;
    const rex_error_spec *spec = rex_error_spec_by_wire(code);
    rex_log_level level = strcmp(code, "internal_error") == 0 ? REX_LOG_ERROR : REX_LOG_WARN;
    if (transfer->outcome == RT_OUTCOME_FAILED || transfer->phase == RT_PHASE_DONE
        || transfer->phase == RT_PHASE_UNSENDABLE)
        return;
    rt_log_failure(transfer, level, code, message, NULL, NULL, NULL);
    memset(&error, 0, sizeof(error));
    error.kind = rt_str(spec != NULL ? rex_error_kind_name(spec->kind) : kind);
    error.code = rt_str(code);
    error.message = rt_str(message);
    error.retryable = spec != NULL && spec->retryable;
    rt_finish_error(transfer, &error, with_partial);
}

static rex_result rt_operation_failure(
    rex_transfer *transfer,
    rex_result result,
    const char *code,
    const char *phase,
    const char *path,
    const rex_fs_error *cause
)
{
    rex_wire_ErrorReply error;
    rex_u8 storage[1024];
    const rex_error_spec *spec;
    char message[256];
    rex_log_level level;
    rex_text message_text;
    if (transfer->outcome == RT_OUTCOME_FAILED)
        return result;
    if (cause == NULL && result != REX_ERR_INVALID)
        code = result == REX_ERR_TIMEOUT ? "request_timeout" : "internal_error";
    code = rt_failure_code(transfer, code, cause);
    if (cause != NULL) {
        rex_text_init(&message_text, message, sizeof(message));
        if (!rex_text_append(&message_text, rt_failure_phase_text(phase))
            || !rex_text_append(&message_text, ": ")
            || !rex_text_append(&message_text, rt_fs_reason_text(cause->reason)))
            strcpy(message, "transfer operation failed");
    } else if (result == REX_ERR_NOMEM) {
        strcpy(message, "transfer allocation failed");
    } else if (result == REX_ERR_TIMEOUT) {
        strcpy(message, "transfer timed out");
    } else {
        rex_text_init(&message_text, message, sizeof(message));
        if (!rex_text_append(&message_text, rt_failure_phase_text(phase))
            || !rex_text_append(&message_text, " failed"))
            strcpy(message, "transfer operation failed");
    }
    level = strcmp(code, "internal_error") == 0 ? REX_LOG_ERROR : REX_LOG_WARN;
    rt_log_failure(transfer, level, code, message, phase, path, cause);
    spec = rex_error_spec_by_wire(code);
    memset(&error, 0, sizeof(error));
    error.code = rt_str(code);
    error.kind = rt_str(spec != NULL ? rex_error_kind_name(spec->kind) : "internal");
    error.retryable = spec != NULL && spec->retryable;
    error.message = rt_str(message);
    error.has_system = cause != NULL || result == REX_ERR_NOMEM;
    if (error.has_system)
        rt_set_system(&error.system, cause, "out_of_memory");
    rt_error_details(
        transfer,
        &error,
        phase,
        cause != NULL             ? rt_fs_kind(cause->reason)
        : result == REX_ERR_NOMEM ? "out_of_memory"
                                  : phase,
        path,
        cause,
        storage,
        sizeof(storage)
    );
    rt_finish_error(transfer, &error, transfer->side == RT_SIDE_IMPORT);
    return result;
}

/* Only the public boundary converts an already queued business
   failure to successful protocol progress. Internal helpers must stop work. */
static rex_result
rt_operation_result(rex_transfer *transfer, rex_result result, const char *phase, rex_error *err)
{
    if (result != REX_OK && transfer->outcome != RT_OUTCOME_FAILED
        && transfer->phase != RT_PHASE_UNSENDABLE)
        rt_operation_failure(transfer, result, "internal_error", phase, NULL, NULL);
    if (transfer->phase == RT_PHASE_UNSENDABLE) {
        rex_error_set(err, transfer->terminal_error, "cannot encode transfer terminal reply");
        return transfer->terminal_error;
    }
    return REX_OK;
}

static rex_result rt_flush_pending(rex_transfer *transfer, rex_error *err)
{
    const void *data;
    rex_result result;

    if (!transfer->pending_active)
        return REX_OK;
    data = (transfer->pending_data != NULL) ? transfer->pending_data : transfer->pending_body.data;
    result = transfer->io.send(
        transfer->io.ctx,
        transfer->stream_id,
        transfer->pending_kind,
        data,
        transfer->pending_len,
        err
    );
    if (result == REX_ERR_AGAIN)
        return REX_OK;
    if (result != REX_OK)
        return result;
    transfer->pending_active = 0;
    transfer->pending_data = NULL;
    transfer->pending_len = 0U;
    if (transfer->phase == RT_PHASE_FINISHING)
        transfer->phase = RT_PHASE_DONE;
    return REX_OK;
}

static rex_result rt_queue_error_message(
    rex_transfer *transfer,
    const char *kind,
    const char *code,
    const char *message,
    int with_partial
)
{
    rt_fail(transfer, kind, code, message, with_partial);
    return REX_ERR_INVALID;
}

static rex_result rt_queue_complete(
    rex_transfer *transfer,
    rex_u64 entries,
    rex_u64 files,
    rex_u64 directories,
    rex_u64 bytes,
    rex_u32 state
)
{
    rex_wire_TransferComplete complete;
    rt_snapshot view;
    rex_result result;

    memset(&complete, 0, sizeof(complete));
    complete.entries = entries;
    complete.files = files;
    complete.directories = directories;
    complete.bytes = bytes;
    complete.destination_state = state;
    rt_build_snapshot(transfer, &complete, &view);
    rex_buf_clear(&transfer->pending_body);
    if (transfer->limits.max_envelope_bytes != 0U
        && (rex_u64)rex_wire_TransferComplete_size(&complete, transfer->protocol_minor) + 10U
               > transfer->limits.max_envelope_bytes)
        return REX_ERR_INVALID;
#if defined(REX_PORT_TEST)
    if (test_terminal_failure(REX_MSG_TRANSFER_COMPLETE))
        return REX_ERR_NOMEM;
#endif
    result = rex_wire_TransferComplete_write(
        &transfer->pending_body,
        &complete,
        transfer->protocol_minor,
        NULL
    );
    if (result != REX_OK)
        return result;
    transfer->pending_active = 1;
    transfer->pending_kind = REX_MSG_TRANSFER_COMPLETE;
    transfer->pending_data = NULL;
    transfer->pending_len = transfer->pending_body.len;
    transfer->outcome = RT_OUTCOME_COMPLETE;
    transfer->phase = RT_PHASE_FINISHING;
    return REX_OK;
}

static int rt_exclude_match_one(const char *pattern, const char *path)
{
    const char *p = pattern;
    const char *s = path;

    while (*p != '\0') {
        if (*p == '*') {
            int double_star = (p[1] == '*');

            if (double_star)
                ++p;
            while (*p == '*')
                ++p;
            if (*p == '\0')
                return 1;
            while (*s != '\0') {
                if (rt_exclude_match_one(p, s))
                    return 1;
                if (!double_star && *s == '/')
                    break;
                ++s;
            }
            return 0;
        }
        if (*p == '?') {
            if (*s == '\0' || *s == '/')
                return 0;
            ++p;
            ++s;
            continue;
        }
        if (*p == '[') {
            const char *close = strchr(p + 1, ']');
            int negate = 0;
            int matched = 0;
            const char *cursor;

            if (close == NULL)
                return 0;
            cursor = p + 1;
            if (*cursor == '!' || *cursor == '^') {
                negate = 1;
                ++cursor;
            }
            if (*s == '\0' || *s == '/')
                return 0;
            while (cursor < close) {
                if (cursor + 2 < close && cursor[1] == '-') {
                    if (*s >= cursor[0] && *s <= cursor[2])
                        matched = 1;
                    cursor += 3;
                } else {
                    if (*s == *cursor)
                        matched = 1;
                    ++cursor;
                }
            }
            if (matched == negate)
                return 0;
            p = close + 1;
            ++s;
            continue;
        }
        if (*p == '\\' && p[1] != '\0')
            ++p;
        if (*p != *s)
            return 0;
        ++p;
        ++s;
    }
    return *s == '\0';
}

static int rt_exclude_pattern_valid(const char *pattern)
{
    const char *cursor = pattern;

    while (*cursor != '\0') {
        if (*cursor == '{' || *cursor == '}')
            return 0;
        if (*cursor == '[') {
            const char *close = strchr(cursor + 1, ']');

            if (close == NULL || (cursor[1] == '[' && cursor[2] == ':'))
                return 0;
            cursor = close + 1;
            continue;
        }
        if (*cursor == '\\') {
            if (cursor[1] == '\0')
                return 0;
            cursor += 2;
            continue;
        }
        ++cursor;
    }
    return 1;
}

#if defined(REX_PORT_TEST)
int rex_transfer_test_component_valid(const char *name)
{
    return name != NULL && rt_component_valid(name, 0);
}

int rex_transfer_test_reserved_name(const char *name)
{
    return name != NULL && rt_reserved_name(name);
}

int rex_transfer_test_exclude_match(const char *pattern, const char *path)
{
    return pattern != NULL && path != NULL && rt_exclude_match_one(pattern, path);
}

int rex_transfer_test_exclude_pattern_valid(const char *pattern)
{
    return pattern != NULL && rt_exclude_pattern_valid(pattern);
}
#endif

static rex_result rt_excluded(rex_transfer *transfer, const char *rel, int directory, int *excluded)
{
    unsigned index;

    *excluded = 0;
    if (rel[0] == '\0')
        return REX_OK;
    for (index = 0U; index < transfer->work.export.exclude_count; ++index) {
        if (rt_exclude_match_one(transfer->work.export.excludes[index], rel)) {
            *excluded = 1;
            return REX_OK;
        }
        if (directory) {
            rex_size length = strlen(rel);
            char *with_slash = transfer->tmp_path;
            if (length + 2U > transfer->path_cap) {
                return rt_operation_failure(
                    transfer,
                    REX_ERR_INVALID,
                    "transfer_limit_exceeded",
                    "exclude",
                    rel,
                    NULL
                );
            }
            memcpy(with_slash, rel, length);
            with_slash[length] = '/';
            with_slash[length + 1U] = '\0';
            if (rt_exclude_match_one(transfer->work.export.excludes[index], with_slash)) {
                *excluded = 1;
                return REX_OK;
            }
        }
    }
    return REX_OK;
}

static rex_result
rt_read_meta(rex_transfer *transfer, const char *path, int follow, rex_fs_meta *meta)
{
    rex_fs_error error;
    rex_result result;
    rex_fs_error_clear(&error);
    result = follow ? rex_fs_stat(path, meta, &error) : rex_fs_lstat(path, meta, &error);
    if (result != REX_OK)
        return rt_operation_failure(
            transfer,
            result,
            "transfer_source_unsupported",
            "source_stat",
            path,
            &error
        );
    return REX_OK;
}

static rex_result rt_source_failure(rex_transfer *transfer, const char *code, const char *message)
{
    return rt_queue_error_message(transfer, "invalid_input", code, message, 0);
}

static rex_result rt_destination_failure(
    rex_transfer *transfer,
    const char *kind,
    const char *code,
    const char *message
)
{
    return rt_queue_error_message(transfer, kind, code, message, 1);
}

static rex_result rt_decode_failure(rex_transfer *transfer, rex_result result, const char *message)
{
    if (result == REX_ERR_NOMEM)
        return rt_operation_failure(transfer, result, "internal_error", "decode", NULL, NULL);
    return rt_queue_error_message(
        transfer,
        "invalid_input",
        "bad_request",
        message,
        transfer->side == RT_SIDE_IMPORT
    );
}

static rex_result rt_export_peer_error(rex_transfer *transfer, rex_view body, rex_error *err)
{
    rex_arena arena;
    rex_wire_ErrorReply error;
    rex_result result;

    rex_arena_init(&arena);
    memset(&error, 0, sizeof(error));
    result = rex_wire_ErrorReply_decode(body, &error, &arena, transfer->protocol_minor, err);
    if (result != REX_OK) {
        rex_arena_reset(&arena);
        return rt_decode_failure(transfer, result, "invalid transfer error");
    }
    rt_log_failure(
        transfer,
        REX_LOG_WARN,
        error.code.data,
        error.message.data,
        "peer_error",
        NULL,
        NULL
    );
    rex_arena_reset(&arena);
    /* The destination already owns the error. Stop the source before FIN,
       without sending a second Error or replacing its cause with cleanup. */
    rt_close_file(transfer, NULL);
    rt_close_dirs(transfer);
    transfer->pending_active = 0;
    transfer->pending_data = NULL;
    transfer->pending_len = 0U;
    transfer->after_send = RT_AFTER_NONE;
    transfer->outcome = RT_OUTCOME_FAILED;
    transfer->phase = RT_PHASE_DONE;
    return REX_OK;
}

static rex_result rt_export_process_accept(
    rex_transfer *transfer,
    rex_message_kind kind,
    rex_view body,
    rex_error *err
)
{
    rex_wire_TransferAccept accept;
    rex_arena arena;
    rex_result result;
    unsigned index;

    if (kind == REX_MSG_ERROR)
        return rt_export_peer_error(transfer, body, err);
    if (kind != REX_MSG_TRANSFER_ACCEPT) {
        return rt_source_failure(transfer, "bad_request", "expected transfer accept");
    }
    rex_arena_init(&arena);
    memset(&accept, 0, sizeof(accept));
    result = rex_wire_TransferAccept_decode(body, &accept, &arena, transfer->protocol_minor, err);
    if (result != REX_OK) {
        rex_arena_reset(&arena);
        return rt_decode_failure(transfer, result, "invalid transfer accept");
    }
    if (accept.compression != REX_WIRE_TRANSFER_COMPRESSION_NONE) {
        rex_arena_reset(&arena);
        return rt_source_failure(
            transfer,
            "transfer_compression_unsupported",
            "this daemon does not support transfer compression"
        );
    }
    if (accept.root_plan.count != transfer->root_count) {
        rex_arena_reset(&arena);
        return rt_source_failure(
            transfer,
            "bad_request",
            "transfer root plan does not match source roots"
        );
    }
    transfer->work.export.root_plan_count = (unsigned)accept.root_plan.count;
    for (index = 0U; index < transfer->work.export.root_plan_count; ++index) {
        rex_str *plans = (rex_str *)accept.root_plan.items;
        char *copy;
        rex_size length;
        rex_size pos;

        if (plans[index].len == 0U || plans[index].len > transfer->limits.max_path_bytes
            || !rex_utf8_valid((const rex_u8 *)plans[index].data, plans[index].len)) {
            rex_arena_reset(&arena);
            return rt_source_failure(transfer, "bad_request", "invalid transfer root plan name");
        }
        length = plans[index].len;
        if ((length == 1U && plans[index].data[0] == '.')
            || (length == 2U && plans[index].data[0] == '.' && plans[index].data[1] == '.')) {
            rex_arena_reset(&arena);
            return rt_source_failure(transfer, "bad_request", "invalid transfer root plan name");
        }
        for (pos = 0U; pos < length; ++pos) {
            if (
                plans[index].data[pos] == '/'
#if defined(REX_PLATFORM_OS2)
                || plans[index].data[pos] == '\\'
#endif
            ) {
                rex_arena_reset(&arena);
                return rt_source_failure(
                    transfer,
                    "bad_request",
                    "invalid transfer root plan name"
                );
            }
        }
        copy = rt_alloc(transfer, length + 1U);
        if (copy == NULL) {
            rex_arena_reset(&arena);
            return REX_ERR_NOMEM;
        }
        memcpy(copy, plans[index].data, length);
        copy[length] = '\0';
        transfer->root_plan[index] = copy;
    }
    rex_arena_reset(&arena);
    transfer->phase = RT_PHASE_STREAM;
    transfer->work.export.next_root = 0U;
    transfer->work.export.root_node_pending = 0;
    return REX_OK;
}

static rex_result rt_export_send_entry(
    rex_transfer *transfer,
    unsigned root_index,
    const char *rel,
    rex_wire_EntryKind kind,
    rex_u64 size,
    int has_mode,
    rex_u32 mode,
    const char *symlink_target
)
{
    rex_wire_EntryStart entry;

    ++transfer->entries;
    if (transfer->entries > transfer->limits.max_entries) {
        rt_fail(
            transfer,
            "resource_exhausted",
            "transfer_limit_exceeded",
            "transfer entry count exceeds the limit",
            0
        );
        return REX_ERR_INVALID;
    }
    memset(&entry, 0, sizeof(entry));
    entry.root_index = root_index;
    entry.rel_path = rt_str(rel);
    entry.kind = kind;
    entry.size = size;
    entry.has_mode = has_mode ? REX_TRUE : REX_FALSE;
    entry.mode = mode;
    entry.has_symlink_target = (symlink_target != NULL) ? REX_TRUE : REX_FALSE;
    if (symlink_target != NULL)
        entry.symlink_target = rt_str(symlink_target);
    rex_buf_clear(&transfer->pending_body);
    if (rex_wire_EntryStart_write(&transfer->pending_body, &entry, transfer->protocol_minor, NULL)
        != REX_OK)
        return REX_ERR_INTERNAL;
    transfer->pending_active = 1;
    transfer->pending_kind = REX_MSG_ENTRY_START;
    transfer->pending_data = NULL;
    transfer->pending_len = transfer->pending_body.len;
    return REX_OK;
}

static rex_result
rt_export_push_dir(rex_transfer *transfer, unsigned root_index, const char *path, const char *rel)
{
    rex_fs_dir *dir = NULL;
    rex_fs_error fs_error;
    char canonical[4096];
    rex_u64 hash = REX_U64_C(1469598103934665603);
    const char *cursor;
    unsigned index;

    if (transfer->work.export.depth >= RT_MAX_DEPTH)
        return rt_source_failure(
            transfer,
            "transfer_source_unsupported",
            "transfer source directory depth exceeded"
        );
    rex_fs_error_clear(&fs_error);
    if (rex_fs_opendir(path, &dir, &fs_error) != REX_OK) {
        return rt_operation_failure(
            transfer,
            REX_ERR_IO,
            "internal_error",
            "source_open_directory",
            path,
            &fs_error
        );
    }
    rex_fs_error_clear(&fs_error);
    if (rex_fs_realpath(path, canonical, sizeof(canonical), &fs_error) == REX_OK) {
        for (cursor = canonical; *cursor != '\0'; ++cursor) {
            hash ^= (rex_u8)*cursor;
            hash *= REX_U64_C(1099511628211);
        }
        for (index = 0U; index < transfer->work.export.depth; ++index) {
            if (transfer->work.export.frames[index].canonical_hash == hash) {
                rt_cleanup_dir(transfer, dir);
                return rt_source_failure(
                    transfer,
                    "transfer_source_unsupported",
                    "transfer source contains a symlink cycle"
                );
            }
        }
    } else {
        rt_cleanup_dir(transfer, dir);
        return rt_operation_failure(
            transfer,
            REX_ERR_IO,
            "internal_error",
            "source_realpath",
            path,
            &fs_error
        );
    }
    transfer->work.export.frames[transfer->work.export.depth].dir = dir;
    transfer->work.export.frames[transfer->work.export.depth].path_len = strlen(path);
    transfer->work.export.frames[transfer->work.export.depth].rel_len = strlen(rel);
    transfer->work.export.frames[transfer->work.export.depth].root_index = root_index;
    transfer->work.export.frames[transfer->work.export.depth].canonical_hash = hash;
    ++transfer->work.export.depth;
    return REX_OK;
}

static rex_result rt_export_node(
    rex_transfer *transfer,
    unsigned root_index,
    const char *path,
    const char *rel,
    const rex_fs_meta *initial_meta,
    int is_root
)
{
    rex_fs_meta meta = *initial_meta;
    rex_fs_error fs_error;
    rex_result result;
    int excluded;

    REX_UNUSED(path);

    result = rt_excluded(transfer, rel, meta.kind == REX_FS_KIND_DIRECTORY, &excluded);
    if (result != REX_OK)
        return result;
    if (excluded)
        return REX_OK;
    if (meta.kind == REX_FS_KIND_SYMLINK) {
        /* Symlinks are handled by the caller with the configured policy. */
        return REX_OK;
    }
    if (meta.kind == REX_FS_KIND_DIRECTORY) {
        result = rt_export_send_entry(
            transfer,
            root_index,
            rel,
            REX_WIRE_ENTRY_KIND_DIRECTORY,
            0U,
            meta.mode != 0U,
            meta.mode,
            NULL
        );
        if (result != REX_OK)
            return result;
        transfer->work.export.pending_root = root_index;
        transfer->after_send = RT_AFTER_DIR_END;
        return REX_OK;
    }
    if (meta.kind == REX_FS_KIND_FILE) {
        result = rt_export_send_entry(
            transfer,
            root_index,
            rel,
            REX_WIRE_ENTRY_KIND_FILE,
            meta.size,
            meta.mode != 0U,
            meta.mode,
            NULL
        );
        if (result != REX_OK)
            return result;
        transfer->work.export.file_size = meta.size;
        transfer->work.export.file_sent = 0U;
        transfer->after_send = RT_AFTER_FILE_OPEN;
        return REX_OK;
    }
    rex_fs_error_clear(&fs_error);
    rt_warn(
        transfer,
        "transfer_skipped_unsupported_entry",
        "Skipped unsupported transfer source entry."
    );
    REX_UNUSED(is_root);
    return REX_OK;
}

static rex_result rt_export_symlink(
    rex_transfer *transfer,
    unsigned root_index,
    const char *path,
    const char *rel,
    const rex_fs_meta *meta,
    rex_wire_TransferSymlinkMode symlink_mode
)
{
    rex_fs_meta followed;
    rex_result result;

    if (symlink_mode == REX_WIRE_TRANSFER_SYMLINK_MODE_SKIP) {
        rt_warn(transfer, "transfer_skipped_symlink", "Skipped symlink transfer source entry.");
        return REX_OK;
    }
    if (symlink_mode == REX_WIRE_TRANSFER_SYMLINK_MODE_FOLLOW) {
        result = rt_read_meta(transfer, path, 1, &followed);
        if (result != REX_OK)
            return result;
        if (followed.kind != REX_FS_KIND_FILE && followed.kind != REX_FS_KIND_DIRECTORY) {
            rt_warn(
                transfer,
                "transfer_skipped_unsupported_entry",
                "Skipped unsupported transfer source symlink."
            );
            return REX_OK;
        }
        return rt_export_node(transfer, root_index, path, rel, &followed, 0);
    }
    {
        char target[4096];
        rex_fs_error fs_error;
        char *target_utf8 = NULL;

        rex_fs_error_clear(&fs_error);
        if (rex_fs_readlink(path, target, sizeof(target), &fs_error) != REX_OK)
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "transfer_source_unsupported",
                "source_readlink",
                path,
                &fs_error
            );
        result = rt_local_to_utf8(transfer, target, &target_utf8, NULL);
        if (result != REX_OK) {
            free(target_utf8);
            return result;
        }
        result = rt_export_send_entry(
            transfer,
            root_index,
            rel,
            REX_WIRE_ENTRY_KIND_SYMLINK,
            0U,
            meta->mode != 0U,
            meta->mode,
            target_utf8
        );
        free(target_utf8);
        if (result == REX_OK)
            transfer->after_send = RT_AFTER_SYMLINK_END;
        return result;
    }
}

static rex_result rt_export_after_send(rex_transfer *transfer)
{
    rt_after_send after = transfer->after_send;

    transfer->after_send = RT_AFTER_NONE;
    if (after == RT_AFTER_DIR_END) {
        rex_wire_EntryEnd end;

        memset(&end, 0, sizeof(end));
        rex_buf_clear(&transfer->pending_body);
        if (rex_wire_EntryEnd_write(&transfer->pending_body, &end, transfer->protocol_minor, NULL)
            != REX_OK)
            return REX_ERR_INTERNAL;
        transfer->pending_active = 1;
        transfer->pending_kind = REX_MSG_ENTRY_END;
        transfer->pending_data = NULL;
        transfer->pending_len = transfer->pending_body.len;
        transfer->after_send = RT_AFTER_DIR_PUSH;
        return REX_OK;
    }
    if (after == RT_AFTER_DIR_PUSH) {
        return rt_export_push_dir(
            transfer,
            transfer->work.export.pending_root,
            transfer->path_buf,
            transfer->rel_buf
        );
    }
    if (after == RT_AFTER_SYMLINK_END) {
        rex_wire_EntryEnd end;

        memset(&end, 0, sizeof(end));
        rex_buf_clear(&transfer->pending_body);
        if (rex_wire_EntryEnd_write(&transfer->pending_body, &end, transfer->protocol_minor, NULL)
            != REX_OK)
            return REX_ERR_INTERNAL;
        transfer->pending_active = 1;
        transfer->pending_kind = REX_MSG_ENTRY_END;
        transfer->pending_data = NULL;
        transfer->pending_len = transfer->pending_body.len;
        return REX_OK;
    }
    if (after == RT_AFTER_FILE_OPEN) {
        rex_fs_error fs_error;
        rex_fs_file *file = NULL;

        rex_fs_error_clear(&fs_error);
        if (rex_fs_open_read(transfer->path_buf, &file, &fs_error) != REX_OK) {
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "internal_error",
                "source_open",
                transfer->path_buf,
                &fs_error
            );
        }
        transfer->work.export.file = file;
        return REX_OK;
    }
    if (after == RT_AFTER_FILE_END) {
        {
            rex_fs_error fs_error;
            rex_result result = rt_close_file(transfer, &fs_error);
            if (result != REX_OK)
                return rt_operation_failure(
                    transfer,
                    result,
                    "internal_error",
                    "source_close",
                    transfer->path_buf,
                    &fs_error
                );
        }
        {
            rex_wire_EntryEnd end;

            memset(&end, 0, sizeof(end));
            rex_buf_clear(&transfer->pending_body);
            if (rex_wire_EntryEnd_write(
                    &transfer->pending_body,
                    &end,
                    transfer->protocol_minor,
                    NULL
                )
                != REX_OK)
                return REX_ERR_INTERNAL;
            transfer->pending_active = 1;
            transfer->pending_kind = REX_MSG_ENTRY_END;
            transfer->pending_data = NULL;
            transfer->pending_len = transfer->pending_body.len;
        }
        return REX_OK;
    }
    return REX_OK;
}

static rex_result rt_export_read_chunk(rex_transfer *transfer, rex_error *err)
{
    rex_u64 entry_remaining = transfer->limits.max_entry_bytes;
    rex_size wanted;
    rex_size got = 0U;
    rex_fs_error fs_error;
    rex_u32 window;
    rex_u32 available;
    unsigned char *buffer;

    if (entry_remaining > transfer->work.export.file_sent)
        entry_remaining -= transfer->work.export.file_sent;
    else
        entry_remaining = 0U;
    if (transfer->bytes > transfer->limits.max_archive_bytes)
        return rt_source_failure(
            transfer,
            "transfer_limit_exceeded",
            "transfer exceeds max_archive_bytes"
        );
    window = transfer->io.window(transfer->io.ctx, transfer->stream_id);
    if (window <= RT_WINDOW_MARGIN)
        return REX_OK;
    available = window - RT_WINDOW_MARGIN;
    wanted = RT_CHUNK_BYTES;
    if (entry_remaining == 0U)
        wanted = 1U;
    else if ((rex_u64)wanted > entry_remaining)
        wanted = (rex_size)entry_remaining;
    if (wanted > available)
        wanted = available;
    if (wanted == 0U)
        return REX_OK;
    buffer = (unsigned char *)transfer->work.export.chunk;
    rex_fs_error_clear(&fs_error);
    {
        rex_result read_result =
            rex_fs_read(transfer->work.export.file, buffer, wanted, &got, &fs_error);

        if (read_result == REX_ERR_INTERRUPTED)
            return REX_ERR_INTERRUPTED;
        if (read_result != REX_OK)
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "internal_error",
                "source_read",
                transfer->path_buf,
                &fs_error
            );
    }
    if (got == 0U) {
        if (transfer->work.export.file_sent != transfer->work.export.file_size)
            rt_warn(
                transfer,
                "transfer_source_size_changed",
                "Transfer source entry size changed while reading."
            );
        transfer->after_send = RT_AFTER_FILE_END;
        return rt_export_after_send(transfer);
    }
    if (got > transfer->limits.max_archive_bytes - transfer->bytes) {
        return rt_source_failure(
            transfer,
            "transfer_limit_exceeded",
            "transfer exceeds max_archive_bytes"
        );
    }
    if (transfer->work.export.file_sent > transfer->limits.max_entry_bytes
        || (rex_u64)got > transfer->limits.max_entry_bytes - transfer->work.export.file_sent) {
        return rt_source_failure(
            transfer,
            "transfer_limit_exceeded",
            "transfer entry exceeds max_entry_bytes"
        );
    }
    transfer->bytes += got;
    transfer->work.export.file_sent += got;
    rt_queue_raw(transfer, buffer, got);
    REX_UNUSED(err);
    return REX_OK;
}

static rex_result rt_export_write_root_start(rex_transfer *transfer, unsigned index)
{
    rex_wire_RootStart start;

    memset(&start, 0, sizeof(start));
    start.root_index = index;
    start.name = rt_str(transfer->root_plan[index]);
    rex_buf_clear(&transfer->pending_body);
    if (rex_wire_RootStart_write(&transfer->pending_body, &start, transfer->protocol_minor, NULL)
        != REX_OK)
        return REX_ERR_INTERNAL;
    transfer->pending_active = 1;
    transfer->pending_kind = REX_MSG_ROOT_START;
    transfer->pending_data = NULL;
    transfer->pending_len = transfer->pending_body.len;
    return REX_OK;
}

static rex_result rt_export_step(rex_transfer *transfer, int *progress, rex_error *err)
{
    rex_fs_meta meta;
    rex_fs_error fs_error;
    rex_result result;

    *progress = 0;
    REX_UNUSED(err);
    if (transfer->work.export.file != NULL) {
        if (transfer->after_send == RT_AFTER_NONE)
            return rt_export_read_chunk(transfer, err);
        return REX_OK;
    }
    if (transfer->work.export.depth > 0U) {
        rt_dir_frame *frame = &transfer->work.export.frames[transfer->work.export.depth - 1U];
        char name[512];
        int has_entry = 0;
        int excluded;
        char *name_utf8 = NULL;

        transfer->path_buf[frame->path_len] = '\0';
        transfer->rel_buf[frame->rel_len] = '\0';
        rex_fs_error_clear(&fs_error);
        if (rex_fs_readdir(frame->dir, name, sizeof(name), &meta, &has_entry, &fs_error)
            != REX_OK) {
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "internal_error",
                "source_readdir",
                transfer->path_buf,
                &fs_error
            );
        }
        *progress = 1;
        if (!has_entry) {
            rex_fs_dir *dir = frame->dir;
            rex_result result;

            frame->dir = NULL;
            --transfer->work.export.depth;
            result = rex_fs_close_dir(dir, &fs_error);
            if (result != REX_OK)
                return rt_operation_failure(
                    transfer,
                    result,
                    "internal_error",
                    "source_close_directory",
                    transfer->path_buf,
                    &fs_error
                );
            if (transfer->work.export.depth == 0U) {
                transfer->path_buf[0] = '\0';
                transfer->rel_buf[0] = '\0';
            } else {
                rt_dir_frame *parent =
                    &transfer->work.export.frames[transfer->work.export.depth - 1U];
                transfer->path_buf[parent->path_len] = '\0';
                transfer->rel_buf[parent->rel_len] = '\0';
            }
            return REX_OK;
        }
        result = rt_local_to_utf8(transfer, name, &name_utf8, NULL);
        if (result != REX_OK) {
            free(name_utf8);
            return result;
        }
        {
            rex_size path_separator =
                frame->path_len != 0U && !rt_is_separator(transfer->path_buf[frame->path_len - 1U])
                    ? 1U
                    : 0U;
            rex_size rel_separator = frame->rel_len != 0U ? 1U : 0U;

            if (rt_path_append_exceeds_limit(
                    frame->path_len,
                    path_separator,
                    strlen(name),
                    transfer->limits.max_path_bytes
                )
                || rt_path_append_exceeds_limit(
                    frame->rel_len,
                    rel_separator,
                    strlen(name_utf8),
                    transfer->limits.max_path_bytes
                )) {
                free(name_utf8);
                return rt_source_failure(
                    transfer,
                    "transfer_limit_exceeded",
                    "transfer source path exceeds max_path_bytes"
                );
            }
        }
        transfer->path_buf[frame->path_len] = '\0';
        if (frame->path_len != 0U && !rt_is_separator(transfer->path_buf[frame->path_len - 1U]))
            strcat(transfer->path_buf, "/");
        strcat(transfer->path_buf, name);
        transfer->rel_buf[frame->rel_len] = '\0';
        if (frame->rel_len != 0U)
            strcat(transfer->rel_buf, "/");
        strcat(transfer->rel_buf, name_utf8);
        free(name_utf8);
        result =
            rt_excluded(transfer, transfer->rel_buf, meta.kind == REX_FS_KIND_DIRECTORY, &excluded);
        if (result != REX_OK)
            return result;
        if (excluded)
            return REX_OK;
        if (meta.kind == REX_FS_KIND_SYMLINK) {
            return rt_export_symlink(
                transfer,
                frame->root_index,
                transfer->path_buf,
                transfer->rel_buf,
                &meta,
                transfer->work.export.symlink_mode
            );
        }
        return rt_export_node(
            transfer,
            frame->root_index,
            transfer->path_buf,
            transfer->rel_buf,
            &meta,
            0
        );
    }
    if (transfer->work.export.root_node_pending) {
        unsigned index = transfer->work.export.next_root - 1U;
        rt_root *root;

        if (index >= transfer->root_count)
            return REX_ERR_INTERNAL;
        root = &transfer->roots[index];
        transfer->work.export.root_node_pending = 0;
        *progress = 1;
        transfer->path_buf[0] = '\0';
        transfer->rel_buf[0] = '\0';
        if ((rex_u64)strlen(root->local_path) > transfer->limits.max_path_bytes
            || (rex_u64)strlen(root->side.export.source_path_utf8) > transfer->limits.max_path_bytes
            || strlen(root->local_path) >= transfer->path_cap)
            return rt_source_failure(
                transfer,
                "transfer_limit_exceeded",
                "transfer source path exceeds max_path_bytes"
            );
        strcpy(transfer->path_buf, root->local_path);
        rex_fs_error_clear(&fs_error);
        result = rt_read_meta(transfer, root->local_path, 0, &meta);
        if (result != REX_OK)
            return result;
        if (meta.kind == REX_FS_KIND_SYMLINK)
            return rt_export_symlink(
                transfer,
                index,
                transfer->path_buf,
                transfer->rel_buf,
                &meta,
                transfer->work.export.symlink_mode
            );
        return rt_export_node(transfer, index, transfer->path_buf, transfer->rel_buf, &meta, 1);
    }
    if (transfer->work.export.next_root < transfer->root_count) {
        unsigned index = transfer->work.export.next_root;
        rex_result result;

        ++transfer->work.export.next_root;
        result = rt_export_write_root_start(transfer, index);
        if (result != REX_OK)
            return result;
        *progress = 1;
        transfer->work.export.root_node_pending = 1;
        return REX_OK;
    }
    if (transfer->phase == RT_PHASE_STREAM) {
        *progress = 1;
        return rt_queue_complete(
            transfer,
            transfer->entries,
            0U,
            0U,
            transfer->bytes,
            REX_WIRE_DESTINATION_STATE_MERGED
        );
    }
    return REX_OK;
}

/* Import-side helpers. */
static rex_result rt_ensure_dir(rex_transfer *transfer, const char *path)
{
    rex_fs_meta meta;
    rex_fs_error fs_error;
    char *parent;
    rex_result result;

    rex_fs_error_clear(&fs_error);
    result = rex_fs_lstat(path, &meta, &fs_error);
    if (result == REX_OK) {
        if (meta.kind == REX_FS_KIND_DIRECTORY)
            return REX_OK;
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "transfer_destination_unsupported",
            "transfer destination parent is not a directory"
        );
    }
    if (fs_error.reason != REX_FS_REASON_NOT_FOUND)
        return rt_operation_failure(
            transfer,
            result,
            "transfer_destination_unsupported",
            "destination_stat",
            path,
            &fs_error
        );
    parent = (char *)malloc(transfer->path_cap);
    if (parent == NULL)
        return REX_ERR_NOMEM;
    if (!rt_parent_path(path, parent, transfer->path_cap)) {
        free(parent);
        return rt_destination_failure(
            transfer,
            "not_found",
            "transfer_parent_missing",
            "transfer destination parent is missing"
        );
    }
    result = rt_ensure_dir(transfer, parent);
    free(parent);
    if (result != REX_OK)
        return result;
    rex_fs_error_clear(&fs_error);
    result = rex_fs_mkdir(path, 0777U, &fs_error);
    if (result != REX_OK && fs_error.reason != REX_FS_REASON_EXISTS)
        return rt_operation_failure(
            transfer,
            result,
            "transfer_destination_unsupported",
            "destination_mkdir",
            path,
            &fs_error
        );
    if (result == REX_OK)
        transfer->work.import.destination_changed = 1;
    return REX_OK;
}

static rex_result rt_remove_tree_start(rex_transfer *transfer, const char *path, int *deferred)
{
    rex_fs_meta meta;
    rex_fs_error fs_error;
    rt_import_state *state = &transfer->work.import;

    *deferred = 0;
    rex_fs_error_clear(&fs_error);
    {
        rex_result result = rex_fs_lstat(path, &meta, &fs_error);

        if (result == REX_ERR_INTERRUPTED)
            return result;
        if (result != REX_OK) {
            if (fs_error.reason == REX_FS_REASON_NOT_FOUND)
                return REX_OK;
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "internal_error",
                "destination_remove",
                path,
                &fs_error
            );
        }
    }
    if (meta.kind != REX_FS_KIND_DIRECTORY) {
        rex_result result;

        rex_fs_error_clear(&fs_error);
        result = rex_fs_unlink(path, &fs_error);
        if (result == REX_ERR_INTERRUPTED)
            return result;
        if (result != REX_OK)
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "internal_error",
                "destination_remove",
                path,
                &fs_error
            );
        state->destination_changed = 1;
        return REX_OK;
    }
    if (state->remove_active || state->remove_depth != 0U)
        return REX_ERR_INTERNAL;
    {
        rex_fs_dir *dir = NULL;
        char *path_copy;

        if (rt_import_remove_reserve(transfer, 1U) != REX_OK)
            return rt_operation_failure(
                transfer,
                REX_ERR_NOMEM,
                "internal_error",
                "destination_remove",
                path,
                NULL
            );
        path_copy = (char *)malloc(strlen(path) + 1U);
        if (path_copy == NULL)
            return rt_operation_failure(
                transfer,
                REX_ERR_NOMEM,
                "internal_error",
                "destination_remove",
                path,
                NULL
            );
        strcpy(path_copy, path);
        rex_fs_error_clear(&fs_error);
        {
            rex_result result = rex_fs_opendir(path, &dir, &fs_error);

            if (result == REX_ERR_INTERRUPTED) {
                free(path_copy);
                return result;
            }
            if (result != REX_OK) {
                free(path_copy);
                return rt_operation_failure(
                    transfer,
                    REX_ERR_IO,
                    "internal_error",
                    "destination_remove",
                    path,
                    &fs_error
                );
            }
        }
        state->remove_frames[0].dir = dir;
        state->remove_frames[0].path = path_copy;
        state->remove_depth = 1U;
        state->remove_active = 1;
    }
    *deferred = 1;
    return REX_OK;
}

static rex_result rt_remove_tree_step(rex_transfer *transfer)
{
    rt_import_state *state = &transfer->work.import;
    unsigned items = 0U;

    while (state->remove_depth > 0U && items < RT_IMPORT_REMOVE_ITEMS_PER_STEP) {
        rt_remove_frame *frame = &state->remove_frames[state->remove_depth - 1U];
        char name[512];
        rex_fs_meta child_meta;
        rex_fs_error fs_error;
        int has_entry = 0;

        rex_fs_error_clear(&fs_error);
        {
            rex_result result =
                rex_fs_readdir(frame->dir, name, sizeof(name), &child_meta, &has_entry, &fs_error);

            if (result == REX_ERR_INTERRUPTED)
                return result;
            if (result != REX_OK)
                return rt_operation_failure(
                    transfer,
                    REX_ERR_IO,
                    "internal_error",
                    "destination_remove",
                    frame->path,
                    &fs_error
                );
        }
        ++items;
        if (!has_entry) {
            rex_fs_dir *dir = frame->dir;
            rex_result result;

            frame->dir = NULL;
            result = rex_fs_close_dir(dir, &fs_error);
            if (result == REX_ERR_INTERRUPTED)
                return result;
            if (result != REX_OK)
                return rt_operation_failure(
                    transfer,
                    REX_ERR_IO,
                    "internal_error",
                    "destination_remove",
                    frame->path,
                    &fs_error
                );
            rex_fs_error_clear(&fs_error);
            result = rex_fs_rmdir(frame->path, &fs_error);
            if (result == REX_ERR_INTERRUPTED)
                return result;
            if (result != REX_OK)
                return rt_operation_failure(
                    transfer,
                    REX_ERR_IO,
                    "internal_error",
                    "destination_remove",
                    frame->path,
                    &fs_error
                );
            state->destination_changed = 1;
            free(frame->path);
            frame->path = NULL;
            --state->remove_depth;
            continue;
        }
        {
            rex_size path_len = strlen(frame->path);
            rex_size name_len = strlen(name);
            rex_size separator =
                path_len != 0U && !rt_is_separator(frame->path[path_len - 1U]) ? 1U : 0U;
            rex_size child_capacity;
            char *child;
            rex_text child_text;

            if (path_len >= transfer->path_cap || separator > transfer->path_cap - path_len
                || name_len >= transfer->path_cap - path_len - separator) {
                return rt_operation_failure(
                    transfer,
                    REX_ERR_INVALID,
                    "transfer_limit_exceeded",
                    "destination_remove",
                    frame->path,
                    NULL
                );
            }
            child_capacity = path_len + separator + name_len + 1U;
            child = (char *)malloc(child_capacity);
            if (child == NULL)
                return rt_operation_failure(
                    transfer,
                    REX_ERR_NOMEM,
                    "internal_error",
                    "destination_remove",
                    frame->path,
                    NULL
                );
            rex_text_init(&child_text, child, child_capacity);
            if (!rex_text_append(&child_text, frame->path)
                || (separator != 0U && !rex_text_append_char(&child_text, rt_separator()))
                || !rex_text_append(&child_text, name)) {
                free(child);
                return rt_operation_failure(
                    transfer,
                    REX_ERR_INVALID,
                    "transfer_limit_exceeded",
                    "destination_remove",
                    frame->path,
                    NULL
                );
            }
            if (child_meta.kind == REX_FS_KIND_DIRECTORY) {
                rex_fs_dir *child_dir = NULL;
                const char *parent_path = frame->path;
                rex_result result;

                if (rt_import_remove_reserve(transfer, state->remove_depth + 1U) != REX_OK) {
                    free(child);
                    return rt_operation_failure(
                        transfer,
                        REX_ERR_NOMEM,
                        "internal_error",
                        "destination_remove",
                        parent_path,
                        NULL
                    );
                }
                rex_fs_error_clear(&fs_error);
                result = rex_fs_opendir(child, &child_dir, &fs_error);
                if (result == REX_ERR_INTERRUPTED) {
                    free(child);
                    return result;
                }
                if (result != REX_OK) {
                    free(child);
                    return rt_operation_failure(
                        transfer,
                        REX_ERR_IO,
                        "internal_error",
                        "destination_remove",
                        parent_path,
                        &fs_error
                    );
                }
                state->remove_frames[state->remove_depth].dir = child_dir;
                state->remove_frames[state->remove_depth].path = child;
                ++state->remove_depth;
            } else {
                rex_result result;

                rex_fs_error_clear(&fs_error);
                result = rex_fs_unlink(child, &fs_error);
                if (result == REX_ERR_INTERRUPTED) {
                    free(child);
                    return result;
                }
                if (result != REX_OK) {
                    free(child);
                    return rt_operation_failure(
                        transfer,
                        REX_ERR_IO,
                        "internal_error",
                        "destination_remove",
                        frame->path,
                        &fs_error
                    );
                }
                free(child);
                state->destination_changed = 1;
            }
        }
    }
    if (state->remove_depth == 0U) {
        state->remove_active = 0;
    }
    return REX_OK;
}

static rex_result
rt_import_ensure_parent(rex_transfer *transfer, const char *path, int allow_create)
{
    char *parent;
    rex_fs_meta meta;
    rex_fs_error fs_error;
    rex_result result;

    parent = (char *)malloc(transfer->path_cap);
    if (parent == NULL)
        return REX_ERR_NOMEM;
    if (!rt_parent_path(path, parent, transfer->path_cap)) {
        free(parent);
        return REX_OK;
    }
    rex_fs_error_clear(&fs_error);
    result = rex_fs_lstat(parent, &meta, &fs_error);
    if (result == REX_OK) {
        free(parent);
        if (meta.kind != REX_FS_KIND_DIRECTORY)
            return rt_destination_failure(
                transfer,
                "invalid_input",
                "transfer_destination_unsupported",
                "transfer destination parent is not a directory"
            );
        return REX_OK;
    }
    if (fs_error.reason != REX_FS_REASON_NOT_FOUND) {
        free(parent);
        return rt_operation_failure(
            transfer,
            result,
            "transfer_destination_unsupported",
            "destination_stat",
            path,
            &fs_error
        );
    }
    if (!allow_create) {
        free(parent);
        return rt_destination_failure(
            transfer,
            "not_found",
            "transfer_parent_missing",
            "transfer destination parent is missing"
        );
    }
    result = rt_ensure_dir(transfer, parent);
    free(parent);
    return result;
}

static rex_result rt_import_commit_root(rex_transfer *transfer, unsigned index)
{
    if (index >= transfer->root_count || transfer->roots[index].side.import.path_utf8 == NULL) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_ERROR, "transfer", "invalid root commit");
        rex_log_uint(&log, "root", index);
        rex_log_uint(&log, "roots", transfer->root_count);
        rex_log_flush(&log);
        return REX_ERR_INTERNAL;
    }
    rt_import_apply_modes(transfer);
    transfer->roots[index].side.import.committed = 1;
    return REX_OK;
}

static void rt_import_apply_modes(rex_transfer *transfer)
{
    unsigned index = transfer->work.import.dir_mode_count;

    while (index > 0U) {
        rex_fs_error fs_error;
        rex_fs_meta meta;

        --index;
        rex_fs_error_clear(&fs_error);
        if (rex_fs_lstat(transfer->work.import.dir_modes[index].path, &meta, &fs_error) != REX_OK
            || rex_fs_chmod(
                   transfer->work.import.dir_modes[index].path,
                   transfer->work.import.dir_modes[index].mode,
                   &fs_error
               ) != REX_OK) {
            rex_log_line log;

            rt_warn(
                transfer,
                "transfer_directory_mode_cleanup_failed",
                "Failed to restore a transfer destination directory mode."
            );
            rex_log_begin(&log, REX_LOG_WARN, "transfer", "directory mode restore failed");
            rex_log_str(&log, "path", transfer->work.import.dir_modes[index].path);
            rex_log_str(&log, "reason", rt_fs_kind(fs_error.reason));
            rex_log_uint(&log, "os_code", (unsigned long)fs_error.native);
            rex_log_flush(&log);
        }
        free(transfer->work.import.dir_modes[index].path);
        transfer->work.import.dir_modes[index].path = NULL;
    }
    transfer->work.import.dir_mode_count = 0U;
}

static rex_result
rt_import_record_dir_mode(rex_transfer *transfer, const char *path, int has_mode, rex_u32 mode)
{
    if (!has_mode)
        return REX_OK;
    if (transfer->work.import.dir_mode_count == transfer->work.import.dir_mode_capacity) {
        unsigned next = transfer->work.import.dir_mode_capacity == 0U
                            ? 16U
                            : transfer->work.import.dir_mode_capacity * 2U;
        rt_dir_mode *items =
            (rt_dir_mode *)realloc(transfer->work.import.dir_modes, next * sizeof(rt_dir_mode));

        if (items == NULL)
            return REX_ERR_NOMEM;
        transfer->work.import.dir_modes = items;
        transfer->work.import.dir_mode_capacity = next;
    }
    transfer->work.import.dir_modes[transfer->work.import.dir_mode_count].path =
        (char *)malloc(strlen(path) + 1U);
    if (transfer->work.import.dir_modes[transfer->work.import.dir_mode_count].path == NULL)
        return REX_ERR_NOMEM;
    strcpy(transfer->work.import.dir_modes[transfer->work.import.dir_mode_count].path, path);
    transfer->work.import.dir_modes[transfer->work.import.dir_mode_count].mode = mode;
    ++transfer->work.import.dir_mode_count;
    return REX_OK;
}

static rex_result
rt_import_root_start(rex_transfer *transfer, const rex_wire_RootStart *start, int *deferred)
{
    rt_root *root;
    rex_result result;
    unsigned index = start->root_index;

    *deferred = 0;

    if (index >= transfer->root_count)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer root index is invalid"
        );
    root = &transfer->roots[index];
    if (root->side.import.started)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer root started twice"
        );
    if (transfer->work.import.file != NULL || transfer->work.import.current_kind != 0U)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer root changed during an open entry"
        );
    if (start->name.len != strlen(transfer->root_plan[index])
        || memcmp(transfer->root_plan[index], start->name.data, start->name.len) != 0)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer root name does not match the plan"
        );
    if (transfer->work.import.current_root_set) {
        rex_result committed = rt_import_commit_root(transfer, transfer->work.import.current_root);

        if (committed != REX_OK)
            return committed;
        transfer->work.import.current_root_set = 0;
    }
    if (transfer->work.import.overwrite == REX_WIRE_TRANSFER_OVERWRITE_REPLACE) {
        result = rt_remove_tree_start(transfer, root->local_path, deferred);

        if (result != REX_OK || *deferred)
            return result;
    }
    transfer->work.import.current_root = index;
    transfer->work.import.current_root_set = 1;
    root->side.import.started = 1;
    result = rt_import_ensure_parent(transfer, root->local_path, 1);
    if (result != REX_OK)
        return result;
    return REX_OK;
}

static rex_result
rt_import_build_full_path(rex_transfer *transfer, const rex_str *rel_utf8, char **out)
{
    const char *cursor;
    rex_size root_len;
    rex_size length;

    root_len = strlen(transfer->roots[transfer->work.import.current_root].local_path);
    if ((rex_u64)root_len > transfer->limits.max_path_bytes)
        return rt_destination_failure(
            transfer,
            "resource_exhausted",
            "transfer_limit_exceeded",
            "transfer destination path exceeds max_path_bytes"
        );
    if (root_len >= transfer->path_cap)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "transfer_destination_unsupported",
            "transfer destination path is too long"
        );
    strcpy(transfer->path_buf, transfer->roots[transfer->work.import.current_root].local_path);
    length = root_len;
    cursor = rel_utf8->data;
    if (rel_utf8->len == 0U) {
        *out = transfer->path_buf;
        return REX_OK;
    }
    if (!rex_utf8_valid((const rex_u8 *)rel_utf8->data, rel_utf8->len))
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer entry path is not valid UTF-8"
        );
    {
        const char *root_utf8 =
            transfer->roots[transfer->work.import.current_root].side.import.path_utf8;
        rex_size wire_length = strlen(root_utf8);
        int wire_ends_separator = wire_length != 0U && rt_is_separator(root_utf8[wire_length - 1U]);

        while (cursor < rel_utf8->data + rel_utf8->len) {
            const char *end = cursor;
            char *local = NULL;
            rex_size part;
            rex_size local_len;
            rex_size local_separator;
            rex_size wire_separator;

            rex_fs_meta parent_meta;
            rex_fs_error parent_error;

            rex_fs_error_clear(&parent_error);
            if (rex_fs_lstat(transfer->path_buf, &parent_meta, &parent_error) == REX_OK
                && parent_meta.kind == REX_FS_KIND_SYMLINK)
                return rt_destination_failure(
                    transfer,
                    "invalid_input",
                    "bad_request",
                    "transfer entry traverses a symlink inside its root"
                );
            while (end < rel_utf8->data + rel_utf8->len && *end != '/')
                ++end;
            part = (rex_size)(end - cursor);
            if (part == 0U)
                return rt_destination_failure(
                    transfer,
                    "invalid_input",
                    "bad_request",
                    "transfer entry path has an empty component"
                );
            {
                char *component = (char *)malloc(part + 1U);
                rex_result result;

                if (component == NULL)
                    return REX_ERR_NOMEM;
                memcpy(component, cursor, part);
                component[part] = '\0';
                if (!rt_component_valid(component, 0) || rt_reserved_name(component)) {
                    free(component);
                    return rt_destination_failure(
                        transfer,
                        "invalid_input",
                        "transfer_destination_unsupported",
                        "transfer destination cannot represent an entry name"
                    );
                }
                result = rt_utf8_to_local(transfer, component, &local, NULL);
                if (result != REX_OK) {
                    free(component);
                    free(local);
                    return result;
                }
                free(component);
            }
            local_len = strlen(local);
            local_separator =
                length != 0U && !rt_is_separator(transfer->path_buf[length - 1U]) ? 1U : 0U;
            wire_separator = wire_length != 0U && !wire_ends_separator ? 1U : 0U;
            if (rt_path_append_exceeds_limit(
                    length,
                    local_separator,
                    local_len,
                    transfer->limits.max_path_bytes
                )
                || rt_path_append_exceeds_limit(
                    wire_length,
                    wire_separator,
                    part,
                    transfer->limits.max_path_bytes
                )) {
                free(local);
                return rt_destination_failure(
                    transfer,
                    "resource_exhausted",
                    "transfer_limit_exceeded",
                    "transfer destination path exceeds max_path_bytes"
                );
            }
            if (rt_path_append_exceeds_limit(
                    length,
                    local_separator,
                    local_len,
                    transfer->path_cap - 1U
                )) {
                free(local);
                return rt_destination_failure(
                    transfer,
                    "invalid_input",
                    "transfer_destination_unsupported",
                    "transfer destination path is too long"
                );
            }
            if (length != 0U && !rt_is_separator(transfer->path_buf[length - 1U]))
                transfer->path_buf[length++] = rt_separator();
            strcpy(transfer->path_buf + length, local);
            length += local_len;
            wire_length += wire_separator + part;
            wire_ends_separator = 0;
            free(local);
            cursor = end;
            if (cursor < rel_utf8->data + rel_utf8->len && *cursor == '/')
                ++cursor;
        }
    }
    *out = transfer->path_buf;
    return REX_OK;
}

static rex_result
rt_import_begin_entry(rex_transfer *transfer, const rex_wire_EntryStart *entry, int *deferred)
{
    char *path = NULL;
    rex_fs_meta meta;
    rex_fs_error fs_error;
    rex_result result;

    *deferred = 0;

    if (!transfer->work.import.current_root_set
        || entry->root_index != transfer->work.import.current_root)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer entry referenced an unknown root"
        );
    if (transfer->work.import.file != NULL || transfer->work.import.current_kind != 0)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer entry already open"
        );
    if (transfer->entries >= transfer->limits.max_entries)
        return rt_destination_failure(
            transfer,
            "resource_exhausted",
            "transfer_limit_exceeded",
            "transfer entry count exceeds the limit"
        );
    if (entry->rel_path.len > transfer->limits.max_path_bytes)
        return rt_destination_failure(
            transfer,
            "resource_exhausted",
            "transfer_limit_exceeded",
            "transfer entry path exceeds max_path_bytes"
        );
    if (entry->kind == REX_WIRE_ENTRY_KIND_SYMLINK && !entry->has_symlink_target)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer symlink entry is missing a target"
        );
    result = rt_import_build_full_path(transfer, &entry->rel_path, &path);
    if (result != REX_OK)
        return result;
    result = rt_import_ensure_parent(transfer, path, 1);
    if (result != REX_OK)
        return result;
    rex_fs_error_clear(&fs_error);
    result = rex_fs_lstat(path, &meta, &fs_error);
    if (result == REX_OK) {
        if (transfer->work.import.overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL)
            return rt_destination_failure(
                transfer,
                "conflict",
                "transfer_destination_exists",
                "transfer destination entry already exists"
            );
        if ((meta.kind == REX_FS_KIND_DIRECTORY && entry->kind != REX_WIRE_ENTRY_KIND_DIRECTORY)
            || (meta.kind != REX_FS_KIND_DIRECTORY && entry->kind == REX_WIRE_ENTRY_KIND_DIRECTORY)
            || meta.kind == REX_FS_KIND_SYMLINK || entry->kind == REX_WIRE_ENTRY_KIND_SYMLINK) {
            if (meta.kind != REX_FS_KIND_SYMLINK
                && (meta.kind == REX_FS_KIND_DIRECTORY
                    || entry->kind == REX_WIRE_ENTRY_KIND_DIRECTORY)
                && transfer->work.import.overwrite != REX_WIRE_TRANSFER_OVERWRITE_REPLACE)
                return rt_destination_failure(
                    transfer,
                    "conflict",
                    "transfer_destination_exists",
                    "transfer destination entry conflicts with a directory"
                );
            result = rt_remove_tree_start(transfer, path, deferred);
            if (result != REX_OK || *deferred)
                return result;
            transfer->work.import.destination_changed = 1;
        }
    } else if (fs_error.reason != REX_FS_REASON_NOT_FOUND) {
        return rt_operation_failure(
            transfer,
            result,
            "transfer_destination_unsupported",
            "destination_stat",
            path,
            &fs_error
        );
    }
    transfer->work.import.current_kind = entry->kind;
    transfer->work.import.current_written = 0U;
    transfer->work.import.current_has_mode = entry->has_mode ? 1 : 0;
    transfer->work.import.current_mode = entry->mode;
    if (entry->kind == REX_WIRE_ENTRY_KIND_DIRECTORY) {
        rex_fs_error_clear(&fs_error);
        if (rex_fs_mkdir(path, 0777U, &fs_error) != REX_OK
            && fs_error.reason != REX_FS_REASON_EXISTS)
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "transfer_destination_unsupported",
                "destination_mkdir",
                path,
                &fs_error
            );
        transfer->work.import.destination_changed = 1;
    } else if (entry->kind == REX_WIRE_ENTRY_KIND_FILE) {
        rex_fs_file *file = NULL;

        rex_fs_error_clear(&fs_error);
        if (rex_fs_open_write(path, &file, &fs_error) != REX_OK)
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "internal_error",
                "destination_open",
                path,
                &fs_error
            );
        transfer->work.import.file = file;
        transfer->work.import.destination_changed = 1;
    } else {
        char *target = NULL;
        char *wire_target = NULL;

        wire_target = (char *)malloc(entry->symlink_target.len + 1U);
        if (wire_target == NULL)
            return REX_ERR_NOMEM;
        memcpy(wire_target, entry->symlink_target.data, entry->symlink_target.len);
        wire_target[entry->symlink_target.len] = '\0';
        result = rt_utf8_to_local(transfer, wire_target, &target, NULL);
        if (result != REX_OK) {
            free(wire_target);
            free(target);
            return result;
        }
        free(wire_target);
        rex_fs_error_clear(&fs_error);
        if (rex_fs_symlink(target, path, &fs_error) != REX_OK) {
            free(target);
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "transfer_destination_unsupported",
                "destination_symlink",
                path,
                &fs_error
            );
        }
        free(target);
        transfer->work.import.destination_changed = 1;
    }
    return REX_OK;
}

static rex_result rt_import_write_data(rex_transfer *transfer, rex_view body)
{
    rex_size offset = 0U;

    if (transfer->work.import.file == NULL
        || transfer->work.import.current_kind != REX_WIRE_ENTRY_KIND_FILE)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer data arrived without a file entry"
        );
    if (transfer->work.import.current_written > transfer->limits.max_entry_bytes
        || (rex_u64)body.len
               > transfer->limits.max_entry_bytes - transfer->work.import.current_written)
        return rt_destination_failure(
            transfer,
            "resource_exhausted",
            "transfer_limit_exceeded",
            "transfer entry exceeds max_entry_bytes"
        );
    if (transfer->bytes > transfer->limits.max_archive_bytes
        || body.len > transfer->limits.max_archive_bytes - transfer->bytes)
        return rt_destination_failure(
            transfer,
            "resource_exhausted",
            "transfer_limit_exceeded",
            "transfer exceeds max_archive_bytes"
        );
    while (offset < body.len) {
        rex_size written = 0U;
        rex_fs_error fs_error;
        rex_result write_result;

        rex_fs_error_clear(&fs_error);
        write_result = rex_fs_write(
            transfer->work.import.file,
            body.data + offset,
            body.len - offset,
            &written,
            &fs_error
        );
        if (write_result == REX_ERR_INTERRUPTED)
            return REX_ERR_INTERRUPTED;
        if (write_result != REX_OK || written == 0U)
            return rt_operation_failure(
                transfer,
                REX_ERR_IO,
                "internal_error",
                "destination_write",
                transfer->path_buf,
                &fs_error
            );
        offset += written;
    }
    transfer->work.import.current_written += body.len;
    transfer->bytes += body.len;
    return REX_OK;
}

static rex_result rt_import_end_entry(rex_transfer *transfer)
{
    if (transfer->work.import.current_kind == 0)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer entry ended without starting"
        );
    if (transfer->work.import.current_kind == REX_WIRE_ENTRY_KIND_FILE) {
        {
            rex_fs_error fs_error;
            rex_result result = rt_close_file(transfer, &fs_error);
            if (result != REX_OK)
                return rt_operation_failure(
                    transfer,
                    result,
                    "internal_error",
                    "destination_close",
                    transfer->path_buf,
                    &fs_error
                );
        }
        if (transfer->work.import.current_has_mode) {
            rex_fs_error fs_error;

            rex_fs_error_clear(&fs_error);
            if (rex_fs_chmod(transfer->path_buf, transfer->work.import.current_mode, &fs_error)
                != REX_OK)
                rt_warn(
                    transfer,
                    "transfer_mode_cleanup_failed",
                    "Failed to set a transfer destination file mode."
                );
        }
        ++transfer->files;
        ++transfer->entries;
    } else if (transfer->work.import.current_kind == REX_WIRE_ENTRY_KIND_DIRECTORY) {
        if (rt_import_record_dir_mode(
                transfer,
                transfer->path_buf,
                transfer->work.import.current_has_mode,
                transfer->work.import.current_mode
            )
            != REX_OK)
            return REX_ERR_NOMEM;
        ++transfer->dirs;
        ++transfer->entries;
    } else {
        ++transfer->files;
        ++transfer->entries;
    }
    transfer->work.import.current_kind = 0;
    transfer->work.import.current_written = 0U;
    return REX_OK;
}

static rex_result rt_import_finish(rex_transfer *transfer)
{
    unsigned index;
    rex_result result;

    if (transfer->outcome == RT_OUTCOME_FAILED)
        return REX_OK;

    if (transfer->work.import.current_kind != 0)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer ended during an open entry"
        );
    for (index = 0U; index < transfer->root_count; ++index) {
        if (!transfer->roots[index].side.import.started)
            return rt_destination_failure(
                transfer,
                "invalid_input",
                "bad_request",
                "transfer ended before all roots arrived"
            );
    }
    if (transfer->work.import.overwrite == REX_WIRE_TRANSFER_OVERWRITE_REPLACE) {
        for (index = 0U; index < transfer->root_count; ++index) {
            rex_result result = rt_import_commit_root(transfer, index);
            if (result != REX_OK)
                return result;
        }
    } else if (transfer->work.import.current_root_set) {
        rex_result result = rt_import_commit_root(transfer, transfer->work.import.current_root);
        if (result != REX_OK)
            return result;
    }
    {
        rex_u32 state =
            !transfer->work.import.destination_existed
                ? REX_WIRE_DESTINATION_STATE_CREATED
                : (transfer->work.import.overwrite == REX_WIRE_TRANSFER_OVERWRITE_REPLACE
                       ? REX_WIRE_DESTINATION_STATE_REPLACED
                       : REX_WIRE_DESTINATION_STATE_MERGED);

        result = rt_queue_complete(
            transfer,
            transfer->entries,
            transfer->files,
            transfer->dirs,
            transfer->bytes,
            state
        );
    }
    if (result != REX_OK) {
        /* The destination succeeded. Like Rust, a completion encoding failure
           aborts this stream without inventing a second operation outcome. */
        transfer->outcome = RT_OUTCOME_COMPLETE;
        transfer->terminal_error = result;
        transfer->phase = RT_PHASE_UNSENDABLE;
    }
    return result;
}

static rex_result rt_import_peer_error(rex_transfer *transfer, rex_view body, rex_error *err)
{
    rex_arena arena;
    rex_wire_ErrorReply error;
    rex_result result;

    if (transfer->phase == RT_PHASE_DONE || transfer->outcome == RT_OUTCOME_FAILED)
        return REX_OK;
    rex_arena_init(&arena);
    memset(&error, 0, sizeof(error));
    result = rex_wire_ErrorReply_decode(body, &error, &arena, transfer->protocol_minor, err);
    if (result != REX_OK) {
        rex_arena_reset(&arena);
        return rt_decode_failure(transfer, result, "invalid transfer error");
    }
    rt_log_failure(
        transfer,
        REX_LOG_WARN,
        error.code.data,
        error.message.data,
        "peer_error",
        NULL,
        NULL
    );
    rt_finish_error(transfer, &error, 1);
    rex_arena_reset(&arena);
    if (transfer->phase == RT_PHASE_UNSENDABLE)
        return transfer->terminal_error;
    return REX_OK;
}

static rex_result rt_import_frame(
    rex_transfer *transfer,
    rex_message_kind kind,
    rex_view body,
    int *deferred,
    rex_error *err
)
{
    rex_arena arena;
    rex_result result = REX_OK;

    *deferred = 0;

    if (kind == REX_MSG_ERROR)
        return rt_import_peer_error(transfer, body, err);
    if (transfer->phase == RT_PHASE_FINISHING)
        return rt_destination_failure(
            transfer,
            "invalid_input",
            "bad_request",
            "transfer data arrived after completion"
        );
    if (kind == REX_MSG_ROOT_START) {
        rex_wire_RootStart start;

        rex_arena_init(&arena);
        memset(&start, 0, sizeof(start));
        result = rex_wire_RootStart_decode(body, &start, &arena, transfer->protocol_minor, err);
        if (result != REX_OK)
            result = rt_decode_failure(transfer, result, "invalid transfer root start");
        else
            result = rt_import_root_start(transfer, &start, deferred);
        rex_arena_reset(&arena);
        return result;
    }
    if (kind == REX_MSG_ENTRY_START) {
        rex_wire_EntryStart entry;

        rex_arena_init(&arena);
        memset(&entry, 0, sizeof(entry));
        result = rex_wire_EntryStart_decode(body, &entry, &arena, transfer->protocol_minor, err);
        if (result != REX_OK)
            result = rt_decode_failure(transfer, result, "invalid transfer entry start");
        else
            result = rt_import_begin_entry(transfer, &entry, deferred);
        rex_arena_reset(&arena);
        return result;
    }
    if (kind == REX_MSG_RAW_DATA) {
        return rt_import_write_data(transfer, body);
    }
    if (kind == REX_MSG_ENTRY_END) {
        rex_wire_EntryEnd end;

        rex_arena_init(&arena);
        memset(&end, 0, sizeof(end));
        result = rex_wire_EntryEnd_decode(body, &end, &arena, transfer->protocol_minor, err);
        rex_arena_reset(&arena);
        if (result != REX_OK)
            return rt_decode_failure(transfer, result, "invalid transfer entry end");
        return rt_import_end_entry(transfer);
    }
    if (kind == REX_MSG_TRANSFER_COMPLETE) {
        rex_wire_TransferComplete complete;

        rex_arena_init(&arena);
        memset(&complete, 0, sizeof(complete));
        result = rex_wire_TransferComplete_decode(
            body,
            &complete,
            &arena,
            transfer->protocol_minor,
            err
        );
        rex_arena_reset(&arena);
        if (result != REX_OK)
            return rt_decode_failure(transfer, result, "invalid transfer completion");
        return rt_import_finish(transfer);
    }
    return rt_destination_failure(
        transfer,
        "invalid_input",
        "bad_request",
        "unexpected transfer frame"
    );
}

rex_result rex_transfer_process(
    rex_transfer *transfer,
    rex_buf *input,
    unsigned max_frames,
    rex_time now,
    rex_bool *made_progress,
    rex_error *err
)
{
    unsigned processed = 0U;

    if (transfer == NULL || input == NULL || made_progress == NULL)
        return REX_ERR_INVALID;
    rex_error_clear(err);
    *made_progress = REX_FALSE;
    if (transfer->phase == RT_PHASE_UNSENDABLE) {
        rex_error_set(err, transfer->terminal_error, "cannot encode transfer terminal reply");
        return transfer->terminal_error;
    }
    if (transfer->side == RT_SIDE_IMPORT && transfer->work.import.remove_active) {
        rex_result result = rt_remove_tree_step(transfer);

        *made_progress = REX_TRUE;
        rt_set_deadline(transfer, now);
        if (result == REX_ERR_INTERRUPTED)
            return result;
        if (result != REX_OK)
            return rt_operation_result(transfer, result, "destination_remove", err);
        /* The frame that started removal remains at the head of input. Let
           the next turn replay it after the owned traversal has completed. */
        return REX_OK;
    }
    while (processed < max_frames && rt_receives_input(transfer)) {
        rex_message_kind kind;
        rex_view body;
        rex_size consumed = 0U;
        rex_envelope_status status;
        rex_result result;
        rex_view input_view;
        int deferred = 0;

        input_view.data = (const rex_u8 *)input->data;
        input_view.len = input->len;
        status = rex_envelope_decode_limited(
            input_view,
            transfer->limits.max_envelope_bytes,
            &kind,
            &body,
            &consumed,
            err
        );
        if (status == REX_ENVELOPE_TRUNCATED)
            return REX_OK;
        if (status != REX_ENVELOPE_OK) {
            rt_fail(
                transfer,
                "invalid_input",
                "bad_request",
                "invalid transfer envelope",
                transfer->side == RT_SIDE_IMPORT
            );
            return rt_operation_result(transfer, REX_OK, "receive", err);
        }
        if (transfer->side == RT_SIDE_EXPORT) {
            if (transfer->phase == RT_PHASE_WAIT_ACCEPT) {
                result = rt_export_process_accept(transfer, kind, body, err);
            } else if (kind == REX_MSG_ERROR) {
                result = rt_export_peer_error(transfer, body, err);
            } else {
                result = rt_source_failure(
                    transfer,
                    "bad_request",
                    "unexpected transfer source message"
                );
            }
        } else {
            result = rt_import_frame(transfer, kind, body, &deferred, err);
        }
        if (result == REX_ERR_INTERRUPTED)
            return result;
        if (result != REX_OK)
            return rt_operation_result(transfer, result, "receive", err);
        if (deferred) {
            *made_progress = REX_TRUE;
            rt_set_deadline(transfer, now);
            return REX_OK;
        }
        rex_buf_consume(input, consumed);
        *made_progress = REX_TRUE;
        rt_set_deadline(transfer, now);
        ++processed;
    }
    if (transfer->phase == RT_PHASE_UNSENDABLE) {
        rex_error_set(err, transfer->terminal_error, "cannot encode transfer terminal reply");
        return transfer->terminal_error;
    }
    return REX_OK;
}

rex_result rex_transfer_flush(
    rex_transfer *transfer,
    rex_size budget,
    rex_time now,
    rex_bool *made_progress,
    rex_error *err
)
{
    rex_result result;
    rex_size used = 0U;
    unsigned steps = 0U;

    if (transfer == NULL || made_progress == NULL)
        return REX_ERR_INVALID;
    rex_error_clear(err);
    *made_progress = REX_FALSE;
    while (transfer->phase != RT_PHASE_DONE) {
        rex_size before;
        rt_phase phase_before;
        int progress = 0;

        if (transfer->phase == RT_PHASE_UNSENDABLE) {
            rex_error_set(err, transfer->terminal_error, "cannot encode transfer terminal reply");
            return transfer->terminal_error;
        }
        if (transfer->pending_active) {
            rex_size length = transfer->pending_len;
            rex_result sent = rt_flush_pending(transfer, err);

            if (sent != REX_OK)
                return sent;
            if (transfer->pending_active)
                return REX_OK;
            used += length;
            *made_progress = REX_TRUE;
            if (transfer->phase == RT_PHASE_DONE)
                break;
            continue;
        }
        if (transfer->phase != RT_PHASE_STREAM)
            break;
        if (transfer->side == RT_SIDE_IMPORT)
            break;
        if (used >= budget || steps >= RT_EXPORT_STEPS_PER_FLUSH)
            break;
        if (transfer->after_send != RT_AFTER_NONE) {
            result = rt_export_after_send(transfer);
            ++steps;
            *made_progress = REX_TRUE;
            if (result == REX_ERR_INTERRUPTED)
                return result;
            if (result != REX_OK) {
                result = rt_operation_result(transfer, result, "source_read", err);
                if (result != REX_OK)
                    return result;
            }
            rt_set_deadline(transfer, now);
            continue;
        }
        before = transfer->bytes;
        phase_before = transfer->phase;
        result = rt_export_step(transfer, &progress, err);
        ++steps;
        if (result == REX_ERR_INTERRUPTED)
            return result;
        if (result != REX_OK) {
            result = rt_operation_result(transfer, result, "source_read", err);
            if (result != REX_OK)
                return result;
        }
        rt_set_deadline(transfer, now);
        if (progress || transfer->bytes != before || transfer->pending_active
            || transfer->phase != phase_before)
            *made_progress = REX_TRUE;
        if (transfer->pending_active)
            continue;
        if (transfer->phase == RT_PHASE_DONE)
            break;
        if (transfer->bytes == before && !progress)
            break;
        if (used >= budget || steps >= RT_EXPORT_STEPS_PER_FLUSH)
            break;
    }
    return REX_OK;
}

rex_result rex_transfer_expire(rex_transfer *transfer, rex_time now, rex_error *err)
{
    if (transfer == NULL)
        return REX_ERR_INVALID;
    rex_error_clear(err);
    if (!rt_receives_input(transfer))
        return rt_operation_result(transfer, REX_OK, "timeout", err);
    if (!rex_time_is_unset(transfer->deadline) && rex_time_reached(now, transfer->deadline)) {
        rt_fail(
            transfer,
            "timeout",
            "request_timeout",
            "transfer timed out",
            transfer->side == RT_SIDE_IMPORT
        );
    }
    return rt_operation_result(transfer, REX_OK, "timeout", err);
}

void rex_transfer_touch(rex_transfer *transfer, rex_time now)
{
    if (transfer != NULL)
        rt_set_deadline(transfer, now);
}

int rex_transfer_finished(const rex_transfer *transfer)
{
    return transfer != NULL && transfer->phase == RT_PHASE_DONE;
}

int rex_transfer_failed(const rex_transfer *transfer)
{
    return transfer != NULL && transfer->outcome == RT_OUTCOME_FAILED;
}

void rex_transfer_abort(rex_transfer *transfer)
{
    if (transfer == NULL)
        return;
    {
        rex_result result = rt_close_file(transfer, NULL);

        if (result != REX_OK) {
            rex_log_line log;

            rex_log_begin(&log, REX_LOG_WARN, "transfer", "abort close failed");
            rex_log_uint(&log, "stream", transfer->stream_id);
            rex_log_result(&log, result);
            rex_log_flush(&log);
        }
    }
    if (transfer->side == RT_SIDE_EXPORT) {
        rt_close_dirs(transfer);
    } else if (transfer->side == RT_SIDE_IMPORT) {
        rt_import_remove_clear(transfer);
        rt_import_apply_modes(transfer);
    }
    if (transfer->side == RT_SIDE_IMPORT && transfer->work.import.dir_modes != NULL) {
        unsigned index;

        for (index = 0U; index < transfer->work.import.dir_mode_count; ++index)
            free(transfer->work.import.dir_modes[index].path);
        free(transfer->work.import.dir_modes);
        transfer->work.import.dir_modes = NULL;
        transfer->work.import.dir_mode_count = 0U;
        transfer->work.import.dir_mode_capacity = 0U;
    }
    if (transfer->outcome == RT_OUTCOME_NONE)
        transfer->outcome = RT_OUTCOME_ABORTED;
    transfer->phase = RT_PHASE_DONE;
    transfer->pending_active = 0;
    transfer->pending_data = NULL;
    transfer->pending_len = 0U;
}

void rex_transfer_free(rex_transfer *transfer)
{
    unsigned index;

    if (transfer == NULL)
        return;
    rex_transfer_abort(transfer);
    for (index = 0U; index < transfer->root_count; ++index) {
        free(transfer->roots[index].local_path);
        free(transfer->roots[index].name_utf8);
        free(transfer->roots[index].name_local);
        if (transfer->side == RT_SIDE_EXPORT)
            free(transfer->roots[index].side.export.source_path_utf8);
        else
            free(transfer->roots[index].side.import.path_utf8);
    }
    if (transfer->side == RT_SIDE_EXPORT) {
        for (index = 0U; index < transfer->work.export.exclude_count; ++index)
            free(transfer->work.export.excludes[index]);
        free(transfer->work.export.source_endpoint_id);
        free(transfer->work.export.chunk);
    } else if (transfer->side == RT_SIDE_IMPORT) {
        free(transfer->work.import.destination_local);
    }
    free(transfer->path_buf);
    free(transfer->rel_buf);
    free(transfer->tmp_path);
    rex_buf_free(&transfer->pending_body);
    rex_arena_reset(&transfer->arena);
#if defined(REX_PLATFORM_OS2)
    if (transfer->encoding != NULL)
        rex_encoding_destroy(transfer->encoding);
#endif
    free(transfer);
}

/* A prepared rejection still owns its typed reply. A non-OK result with
   *out set means that reply cannot be sent; the owner must reset this stream. */
static rex_result rt_open_result(rex_transfer *transfer, rex_transfer **out, rex_error *err)
{
    *out = transfer;
    return rt_operation_result(transfer, REX_OK, "prepare", err);
}

/* -------- open preparation -------- */

static rex_result rt_root_metadata(
    rex_transfer *transfer,
    const char *local_path,
    rex_wire_TransferSymlinkMode symlink_mode,
    rex_fs_kind *kind,
    rex_u64 *size,
    rex_u32 *mode
)
{
    rex_fs_meta meta;
    rex_result result;

    result = rt_read_meta(transfer, local_path, 0, &meta);
    if (result != REX_OK)
        return result;
    if (meta.kind == REX_FS_KIND_SYMLINK && symlink_mode == REX_WIRE_TRANSFER_SYMLINK_MODE_FOLLOW) {
        result = rt_read_meta(transfer, local_path, 1, &meta);
        if (result != REX_OK)
            return result;
    }
    *kind = meta.kind;
    *size = meta.size;
    *mode = meta.mode;
    return REX_OK;
}

rex_result rex_transfer_export_open(
    rex_transfer **out,
    const rex_transfer_io *io,
    rex_u32 stream_id,
    rex_u16 protocol_minor,
    const char *daemon_id,
    const char *instance,
    const rex_wire_ExportOpen *open,
    const rex_transfer_limits *limits,
    rex_error *err
)
{
    rex_transfer *transfer;
    unsigned index;
    rex_size plan_bytes = 0U;
    rex_size endpoint_len;

    if (out == NULL || io == NULL || open == NULL || limits == NULL)
        return REX_ERR_INVALID;
    if (limits->max_path_bytes >= (rex_u64)REX_SIZE_MAX) {
        rex_error_set(err, REX_ERR_INVALID, "invalid transfer path capacity");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    rex_error_clear(err);
    transfer = (rex_transfer *)calloc(1U, sizeof(*transfer));
    if (transfer == NULL)
        return REX_ERR_NOMEM;
    transfer->io = *io;
    transfer->stream_id = stream_id;
    transfer->protocol_minor = protocol_minor;
    transfer->side = RT_SIDE_EXPORT;
    transfer->phase = RT_PHASE_WAIT_ACCEPT;
    transfer->work.export.symlink_mode = open->symlink_mode;
    transfer->limits = *limits;
    rex_arena_init(&transfer->arena);
    rex_buf_init(&transfer->pending_body);
    transfer->path_cap = (rex_size)limits->max_path_bytes + 1U;
    if (transfer->path_cap < 512U)
        transfer->path_cap = 512U;
    transfer->path_buf = (char *)malloc(transfer->path_cap);
    transfer->rel_buf = (char *)malloc(transfer->path_cap);
    transfer->tmp_path = (char *)malloc(transfer->path_cap);
    transfer->work.export.chunk = (char *)malloc(RT_CHUNK_BYTES);
    if (transfer->path_buf == NULL || transfer->rel_buf == NULL || transfer->tmp_path == NULL
        || transfer->work.export.chunk == NULL) {
        rex_transfer_free(transfer);
        return REX_ERR_NOMEM;
    }
    endpoint_len = strlen(daemon_id) + strlen(instance) + 2U;
    transfer->work.export.source_endpoint_id = (char *)malloc(endpoint_len);
    if (transfer->work.export.source_endpoint_id == NULL) {
        rex_transfer_free(transfer);
        return REX_ERR_NOMEM;
    }
    {
        rex_text endpoint_text;
        rex_text_init(&endpoint_text, transfer->work.export.source_endpoint_id, endpoint_len);
        if (!rex_text_append(&endpoint_text, daemon_id)
            || !rex_text_append_char(&endpoint_text, '/')
            || !rex_text_append(&endpoint_text, instance)) {
            rex_transfer_free(transfer);
            return REX_ERR_INTERNAL;
        }
    }
#if defined(REX_PLATFORM_OS2)
    {
        rex_result result = rex_encoding_create(&transfer->encoding, err);
        if (result != REX_OK) {
            rt_operation_failure(transfer, result, "internal_error", "encoding_init", NULL, NULL);
            return rt_open_result(transfer, out, err);
        }
    }
#endif
    if (open->compression != REX_WIRE_TRANSFER_COMPRESSION_NONE) {
        rt_fail(
            transfer,
            "unsupported",
            "transfer_compression_unsupported",
            "this daemon does not support transfer compression",
            0
        );
        return rt_open_result(transfer, out, err);
    }
    if (open->sources.count == 0U || open->sources.count > RT_MAX_ROOTS
        || open->sources.count > limits->max_entries) {
        char message[128];
        rex_text text;

        rex_text_init(&text, message, sizeof(message));
        (void)rex_text_append(&text, "transfer source count ");
        (void)rex_text_append_ulong(&text, (unsigned long)open->sources.count);
        (void)rex_text_append(&text, " exceeds the limit (roots=");
        (void)rex_text_append_ulong(&text, (unsigned long)RT_MAX_ROOTS);
        (void)rex_text_append(&text, " entries=");
        (void)rex_text_append_ulong(&text, (unsigned long)limits->max_entries);
        (void)rex_text_append(&text, ")");
        rt_fail(transfer, "resource_exhausted", "transfer_limit_exceeded", message, 0);
        return rt_open_result(transfer, out, err);
    }
    if (open->exclude.count > RT_MAX_EXCLUDES) {
        rt_fail(
            transfer,
            "resource_exhausted",
            "transfer_limit_exceeded",
            "transfer exclude count exceeds the limit",
            0
        );
        return rt_open_result(transfer, out, err);
    }
    transfer->work.export.exclude_count = (unsigned)open->exclude.count;
    for (index = 0U; index < transfer->work.export.exclude_count; ++index) {
        rex_str *patterns = (rex_str *)open->exclude.items;
        char *copy;

        if (patterns[index].len == 0U || patterns[index].len > limits->max_path_bytes
            || !rex_utf8_valid((const rex_u8 *)patterns[index].data, patterns[index].len)) {
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_failed",
                "invalid transfer exclude pattern",
                0
            );
            return rt_open_result(transfer, out, err);
        }
        copy = (char *)malloc(patterns[index].len + 1U);
        if (copy == NULL) {
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        memcpy(copy, patterns[index].data, patterns[index].len);
        copy[patterns[index].len] = '\0';
        if (!rt_exclude_pattern_valid(copy)) {
            free(copy);
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_failed",
                "unsupported transfer exclude pattern",
                0
            );
            return rt_open_result(transfer, out, err);
        }
        transfer->work.export.excludes[index] = copy;
        plan_bytes += patterns[index].len;
    }
    transfer->root_count = (unsigned)open->sources.count;
    for (index = 0U; index < transfer->root_count; ++index) {
        rex_str *sources = (rex_str *)open->sources.items;
        char *source_utf8;
        char *source_local = NULL;
        char *name_utf8 = NULL;
        char *parent = NULL;
        rex_size leaf_len;
        const char *leaf;
        rex_fs_meta meta;
        rex_fs_error fs_error;
        rex_fs_kind kind = REX_FS_KIND_OTHER;
        rex_u64 size;
        rex_u32 mode;

        if (!rex_utf8_valid((const rex_u8 *)sources[index].data, sources[index].len)) {
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_source_unsupported",
                "transfer source path is not valid UTF-8",
                0
            );
            break;
        }
        source_utf8 = (char *)malloc(sources[index].len + 1U);
        if (source_utf8 == NULL) {
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        memcpy(source_utf8, sources[index].data, sources[index].len);
        source_utf8[sources[index].len] = '\0';
        if (!rt_path_absolute(source_utf8)) {
            free(source_utf8);
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_path_not_absolute",
                "transfer source path is not absolute",
                0
            );
            break;
        }
        rt_trim_trailing_separators(source_utf8);
        if (strlen(source_utf8) > limits->max_path_bytes) {
            free(source_utf8);
            rt_fail(
                transfer,
                "resource_exhausted",
                "transfer_limit_exceeded",
                "transfer source path exceeds max_path_bytes",
                0
            );
            break;
        }
        plan_bytes += sources[index].len;
        if (rt_utf8_to_local(transfer, source_utf8, &source_local, NULL) != REX_OK) {
            free(source_utf8);
            break;
        }
        rt_trim_trailing_separators(source_local);
        {
            char resolved[4096];
            rex_size cap = sizeof(resolved);

            rex_fs_error_clear(&fs_error);
            if (rex_fs_lstat(source_local, &meta, &fs_error) != REX_OK) {
                rt_operation_failure(
                    transfer,
                    REX_ERR_IO,
                    "transfer_source_missing",
                    "source_stat",
                    source_utf8,
                    &fs_error
                );
                free(source_utf8);
                free(source_local);

                break;
            }
            if (meta.kind == REX_FS_KIND_SYMLINK
                && open->symlink_mode == REX_WIRE_TRANSFER_SYMLINK_MODE_PRESERVE) {
                char *slash = strrchr(source_local, rt_separator());
#if defined(REX_PLATFORM_OS2)
                char *other = strrchr(source_local, '/');
                if (other != NULL && (slash == NULL || other > slash))
                    slash = other;
#endif
                if (slash == NULL || slash == source_local) {
                    free(source_utf8);
                    free(source_local);
                    rt_fail(
                        transfer,
                        "invalid_input",
                        "transfer_source_unsupported",
                        "cannot resolve transfer source symlink",
                        0
                    );
                    break;
                }
                parent = (char *)malloc((rex_size)(slash - source_local) + 1U);
                if (parent == NULL) {
                    free(source_utf8);
                    free(source_local);
                    rex_transfer_free(transfer);
                    return REX_ERR_NOMEM;
                }
                memcpy(parent, source_local, (rex_size)(slash - source_local));
                parent[(rex_size)(slash - source_local)] = '\0';
                rex_fs_error_clear(&fs_error);
                if (rex_fs_realpath(parent, resolved, cap, &fs_error) != REX_OK) {
                    rt_operation_failure(
                        transfer,
                        REX_ERR_IO,
                        "transfer_source_missing",
                        "source_realpath",
                        source_utf8,
                        &fs_error
                    );
                    free(parent);
                    free(source_utf8);
                    free(source_local);

                    break;
                }
                if (strlen(resolved) + strlen(slash + 1) + 2U > transfer->path_cap) {
                    rt_operation_failure(
                        transfer,
                        REX_ERR_INVALID,
                        "transfer_limit_exceeded",
                        "source_realpath",
                        source_utf8,
                        NULL
                    );
                    free(parent);
                    free(source_utf8);
                    free(source_local);
                    break;
                }
                {
                    rex_text path_text;
                    rex_text_init(&path_text, transfer->tmp_path, transfer->path_cap);
                    if (!rex_text_append(&path_text, resolved)
                        || !rex_text_append_char(&path_text, rt_separator())
                        || !rex_text_append(&path_text, slash + 1)) {
                        rt_operation_failure(
                            transfer,
                            REX_ERR_INVALID,
                            "transfer_limit_exceeded",
                            "source_realpath",
                            source_utf8,
                            NULL
                        );
                        free(parent);
                        free(source_utf8);
                        free(source_local);
                        break;
                    }
                }
            } else {
                rex_fs_error_clear(&fs_error);
                if (rex_fs_realpath(source_local, resolved, cap, &fs_error) != REX_OK) {
                    rt_operation_failure(
                        transfer,
                        REX_ERR_IO,
                        "transfer_source_missing",
                        "source_realpath",
                        source_utf8,
                        &fs_error
                    );
                    free(source_utf8);
                    free(source_local);

                    break;
                }
                if (strlen(resolved) >= transfer->path_cap) {
                    rt_operation_failure(
                        transfer,
                        REX_ERR_INVALID,
                        "transfer_limit_exceeded",
                        "source_realpath",
                        source_utf8,
                        NULL
                    );
                    free(source_utf8);
                    free(source_local);
                    break;
                }
                strcpy(transfer->tmp_path, resolved);
            }
        }
        leaf = rt_leaf(source_local, &leaf_len);
        if (leaf_len == 0U || leaf_len > limits->max_path_bytes) {
            free(parent);
            free(source_utf8);
            free(source_local);
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_source_unsupported",
                "transfer source root name is invalid",
                0
            );
            break;
        }
        if (rt_local_to_utf8(transfer, leaf, &name_utf8, NULL) != REX_OK) {
            free(parent);
            free(source_utf8);
            free(source_local);
            break;
        }
        if (rt_root_metadata(transfer, source_local, open->symlink_mode, &kind, &size, &mode)
            != REX_OK) {
            free(parent);
            free(name_utf8);
            free(source_utf8);
            free(source_local);
            break;
        }
        if (kind == REX_FS_KIND_SYMLINK
            && open->symlink_mode == REX_WIRE_TRANSFER_SYMLINK_MODE_SKIP) {
            free(parent);
            free(name_utf8);
            free(source_utf8);
            free(source_local);
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_source_unsupported",
                "transfer source symlink was skipped by policy",
                0
            );
            break;
        }
        if (kind != REX_FS_KIND_FILE && kind != REX_FS_KIND_DIRECTORY
            && kind != REX_FS_KIND_SYMLINK) {
            free(parent);
            free(name_utf8);
            free(source_utf8);
            free(source_local);
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_source_unsupported",
                "transfer source root is an unsupported file type",
                0
            );
            break;
        }
        {
            char *canonical_utf8 = NULL;

            if (rt_local_to_utf8(transfer, transfer->tmp_path, &canonical_utf8, NULL) != REX_OK) {
                free(parent);
                free(name_utf8);
                free(source_utf8);
                free(source_local);
                free(canonical_utf8);
                break;
            }
            free(source_utf8);
            source_utf8 = canonical_utf8;
        }
        transfer->roots[index].local_path = (char *)malloc(strlen(transfer->tmp_path) + 1U);
        transfer->roots[index].name_utf8 = name_utf8;
        transfer->roots[index].name_local = source_local;
        transfer->roots[index].side.export.source_path_utf8 = source_utf8;
        transfer->roots[index].side.export.kind = kind;
        if (transfer->roots[index].local_path == NULL) {
            free(parent);
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        strcpy(transfer->roots[index].local_path, transfer->tmp_path);
        free(parent);
        REX_UNUSED(size);
        REX_UNUSED(mode);
    }
    if (transfer->phase == RT_PHASE_WAIT_ACCEPT) {
        rex_wire_Roots roots;
        rex_wire_Root *items;
        rex_result result;

        if (plan_bytes > RT_PLAN_BYTES) {
            rt_fail(
                transfer,
                "resource_exhausted",
                "transfer_limit_exceeded",
                "transfer source paths exceed the plan limit",
                0
            );
            return rt_open_result(transfer, out, err);
        }
        items = (rex_wire_Root *)rt_alloc(transfer, transfer->root_count * sizeof(rex_wire_Root));
        if (items == NULL) {
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        memset(items, 0, transfer->root_count * sizeof(rex_wire_Root));
        for (index = 0U; index < transfer->root_count; ++index) {
            items[index].name = rt_str(transfer->roots[index].name_utf8);
            items[index].kind =
                (rex_u32)(transfer->roots[index].side.export.kind == REX_FS_KIND_DIRECTORY
                              ? REX_WIRE_ROOT_KIND_DIRECTORY
                          : transfer->roots[index].side.export.kind == REX_FS_KIND_SYMLINK
                              ? REX_WIRE_ROOT_KIND_SYMLINK
                              : REX_WIRE_ROOT_KIND_FILE);
            items[index].has_source_path = REX_TRUE;
            items[index].source_path = rt_str(transfer->roots[index].side.export.source_path_utf8);
        }
        memset(&roots, 0, sizeof(roots));
        roots.source_endpoint_id = rt_str(transfer->work.export.source_endpoint_id);
        roots.roots.items = items;
        roots.roots.count = transfer->root_count;
        roots.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
        rex_buf_clear(&transfer->pending_body);
        result =
            rex_wire_Roots_write(&transfer->pending_body, &roots, transfer->protocol_minor, err);
        if (result != REX_OK) {
            rex_transfer_free(transfer);
            return result;
        }
        transfer->pending_active = 1;
        transfer->pending_kind = REX_MSG_ROOTS;
        transfer->pending_data = NULL;
        transfer->pending_len = transfer->pending_body.len;
    }
    return rt_open_result(transfer, out, err);
}

static int rt_root_name_duplicate(rex_transfer *transfer, const char *name, unsigned index)
{
    unsigned other;

    for (other = 0U; other < index; ++other) {
        if (transfer->root_plan[other] != NULL
            && rex_fs_name_equal(transfer->root_plan[other], name))
            return 1;
    }
    return 0;
}

rex_result rex_transfer_import_open(
    rex_transfer **out,
    const rex_transfer_io *io,
    rex_u32 stream_id,
    rex_u16 protocol_minor,
    const char *daemon_id,
    const char *instance,
    const rex_wire_ImportOpen *open,
    const rex_transfer_limits *limits,
    rex_error *err
)
{
    rex_transfer *transfer;
    char *destination_utf8 = NULL;
    char *destination_local = NULL;
    rex_fs_meta destination_meta;
    rex_fs_error fs_error;
    int destination_exists = 0;
    int destination_is_dir = 0;
    int follow_symlink = 0;
    unsigned index;
    char *endpoint = NULL;

    if (out == NULL || io == NULL || open == NULL || limits == NULL)
        return REX_ERR_INVALID;
    if (limits->max_path_bytes >= (rex_u64)REX_SIZE_MAX) {
        rex_error_set(err, REX_ERR_INVALID, "invalid transfer path capacity");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    rex_error_clear(err);
    transfer = (rex_transfer *)calloc(1U, sizeof(*transfer));
    if (transfer == NULL)
        return REX_ERR_NOMEM;
    transfer->io = *io;
    transfer->stream_id = stream_id;
    transfer->protocol_minor = protocol_minor;
    transfer->side = RT_SIDE_IMPORT;
    transfer->phase = RT_PHASE_STREAM;
    transfer->limits = *limits;
    transfer->work.import.overwrite = open->overwrite;
    transfer->work.import.create_parent = open->create_parent ? 1 : 0;
    rex_arena_init(&transfer->arena);
    rex_buf_init(&transfer->pending_body);
    transfer->path_cap = (rex_size)limits->max_path_bytes + 1U;
    if (transfer->path_cap < 512U)
        transfer->path_cap = 512U;
    transfer->path_buf = (char *)malloc(transfer->path_cap);
    transfer->rel_buf = (char *)malloc(transfer->path_cap);
    transfer->tmp_path = (char *)malloc(transfer->path_cap);
    if (transfer->path_buf == NULL || transfer->rel_buf == NULL || transfer->tmp_path == NULL) {
        rex_transfer_free(transfer);
        return REX_ERR_NOMEM;
    }
#if defined(REX_PLATFORM_OS2)
    {
        rex_result result = rex_encoding_create(&transfer->encoding, err);
        if (result != REX_OK) {
            rt_operation_failure(transfer, result, "internal_error", "encoding_init", NULL, NULL);
            return rt_open_result(transfer, out, err);
        }
    }
#endif
    if (open->compression != REX_WIRE_TRANSFER_COMPRESSION_NONE) {
        rt_fail(
            transfer,
            "unsupported",
            "transfer_compression_unsupported",
            "this daemon does not support transfer compression",
            1
        );
        return rt_open_result(transfer, out, err);
    }
    if (open->roots.count == 0U || open->roots.count > RT_MAX_ROOTS
        || open->roots.count > limits->max_entries) {
        rt_fail(
            transfer,
            "resource_exhausted",
            "transfer_limit_exceeded",
            "transfer root count exceeds the limit",
            1
        );
        return rt_open_result(transfer, out, err);
    }
    if (!rex_utf8_valid((const rex_u8 *)open->destination.data, open->destination.len)) {
        rt_fail(
            transfer,
            "invalid_input",
            "transfer_destination_unsupported",
            "transfer destination path is not valid UTF-8",
            1
        );
        return rt_open_result(transfer, out, err);
    }
    destination_utf8 = (char *)malloc(open->destination.len + 1U);
    if (destination_utf8 == NULL) {
        rex_transfer_free(transfer);
        return REX_ERR_NOMEM;
    }
    memcpy(destination_utf8, open->destination.data, open->destination.len);
    destination_utf8[open->destination.len] = '\0';
    if (!rt_path_absolute(destination_utf8)) {
        free(destination_utf8);
        rt_fail(
            transfer,
            "invalid_input",
            "transfer_path_not_absolute",
            "transfer destination path is not absolute",
            1
        );
        return rt_open_result(transfer, out, err);
    }
    rt_trim_trailing_separators(destination_utf8);
    if (strlen(destination_utf8) > limits->max_path_bytes) {
        free(destination_utf8);
        rt_fail(
            transfer,
            "resource_exhausted",
            "transfer_limit_exceeded",
            "transfer destination path exceeds max_path_bytes",
            1
        );
        return rt_open_result(transfer, out, err);
    }
    if (rt_utf8_to_local(transfer, destination_utf8, &destination_local, NULL) != REX_OK) {
        free(destination_utf8);
        return rt_open_result(transfer, out, err);
    }
    rt_trim_trailing_separators(destination_local);
    {
        char resolved[4096];
        rex_result result;

        /* Resolve ancestors while preserving the requested leaf. Policy is
           applied to that entry, including dangling links, before following. */
        result = rex_fs_resolve_entry(destination_local, resolved, sizeof(resolved), &fs_error);
        if (result == REX_OK) {
            rex_fs_error_clear(&fs_error);
            if (rex_fs_lstat(resolved, &destination_meta, &fs_error) == REX_OK) {
                destination_exists = 1;
                follow_symlink = destination_meta.kind == REX_FS_KIND_SYMLINK
                                 && open->has_destination_symlink_mode
                                 && open->destination_symlink_mode
                                        == REX_WIRE_TRANSFER_DESTINATION_SYMLINK_MODE_FOLLOW;
            } else if (fs_error.reason != REX_FS_REASON_NOT_FOUND) {
                result = REX_ERR_IO;
            }
        }
        if (result == REX_OK && follow_symlink) {
            if (open->overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL) {
                free(destination_local);
                free(destination_utf8);
                rt_fail(
                    transfer,
                    "conflict",
                    "transfer_destination_exists",
                    "transfer destination entry already exists",
                    1
                );
                return rt_open_result(transfer, out, err);
            }
            result = rex_fs_stat(resolved, &destination_meta, &fs_error);
            if (result == REX_OK && destination_meta.kind != REX_FS_KIND_FILE
                && destination_meta.kind != REX_FS_KIND_DIRECTORY) {
                rex_fs_error_clear(&fs_error);
                fs_error.reason = REX_FS_REASON_INVALID;
                result = REX_ERR_INVALID;
            }
            if (result == REX_OK)
                result = rex_fs_realpath(resolved, resolved, sizeof(resolved), &fs_error);
        }
        if (result != REX_OK) {
            rt_operation_failure(
                transfer,
                result,
                "transfer_destination_unsupported",
                "destination_resolve",
                destination_utf8,
                &fs_error
            );
            free(destination_utf8);
            free(destination_local);
            return rt_open_result(transfer, out, err);
        }
        free(destination_local);
        destination_local = (char *)malloc(strlen(resolved) + 1U);
        if (destination_local == NULL) {
            free(destination_utf8);
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        strcpy(destination_local, resolved);
    }
    transfer->work.import.destination_local = destination_local;
    destination_is_dir = destination_exists && destination_meta.kind == REX_FS_KIND_DIRECTORY;
    /* Auto may place a directory source inside a directory target, but it
       must not replace a file reached through the requested symlink. */
    if (follow_symlink && open->mode == REX_WIRE_TRANSFER_MODE_AUTO && open->roots.count == 1U
        && !destination_is_dir
        && ((rex_wire_Root *)open->roots.items)[0].kind == REX_WIRE_ROOT_KIND_DIRECTORY) {
        free(destination_utf8);
        rt_fail(
            transfer,
            "invalid_input",
            "transfer_destination_unsupported",
            "directory source cannot use a file symlink target in auto mode",
            1
        );
        return rt_open_result(transfer, out, err);
    }
    /* All plans and returned paths must use the same resolved destination. */
    free(destination_utf8);
    destination_utf8 = NULL;
    if (rt_local_to_utf8(transfer, destination_local, &destination_utf8, NULL) != REX_OK) {
        free(destination_utf8);
        return rt_open_result(transfer, out, err);
    }
    transfer->work.import.destination_existed = destination_exists;
    if (open->mode == REX_WIRE_TRANSFER_MODE_EXACT) {
        if (open->roots.count != 1U) {
            free(destination_utf8);
            rt_fail(
                transfer,
                "invalid_input",
                "bad_request",
                "exact transfer requires one source root",
                1
            );
            return rt_open_result(transfer, out, err);
        }
        transfer->work.import.dest_mode = REX_WIRE_TRANSFER_MODE_EXACT;
    } else if (open->mode == REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY) {
        if (destination_exists && !destination_is_dir) {
            free(destination_utf8);
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_destination_unsupported",
                "into_directory destination must be a directory",
                1
            );
            return rt_open_result(transfer, out, err);
        }
        transfer->work.import.dest_mode = REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY;
    } else {
        if (destination_is_dir || open->roots.count > 1U) {
            transfer->work.import.dest_mode = REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY;
        } else {
            if (open->roots.count != 1U) {
                free(destination_utf8);
                rt_fail(
                    transfer,
                    "invalid_input",
                    "bad_request",
                    "auto transfer requires one root unless the destination is a directory",
                    1
                );
                return rt_open_result(transfer, out, err);
            }
            transfer->work.import.dest_mode = REX_WIRE_TRANSFER_MODE_EXACT;
        }
    }
    transfer->root_count = (unsigned)open->roots.count;
    for (index = 0U; index < transfer->root_count; ++index) {
        rex_wire_Root *roots = (rex_wire_Root *)open->roots.items;
        char *name_utf8 = NULL;
        char *name_local = NULL;
        char *root_path = NULL;
        rex_size length;

        if (roots[index].kind == REX_WIRE_ROOT_KIND_MULTIPLE) {
            free(destination_utf8);
            rt_fail(
                transfer,
                "invalid_input",
                "bad_request",
                "multiple root kind is not valid in an import",
                1
            );
            return rt_open_result(transfer, out, err);
        }
        if (!rex_utf8_valid((const rex_u8 *)roots[index].name.data, roots[index].name.len)
            || roots[index].name.len == 0U || roots[index].name.len > limits->max_path_bytes) {
            free(destination_utf8);
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_destination_unsupported",
                "transfer root name is invalid",
                1
            );
            return rt_open_result(transfer, out, err);
        }
        name_utf8 = (char *)malloc(roots[index].name.len + 1U);
        if (name_utf8 == NULL) {
            free(destination_utf8);
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        memcpy(name_utf8, roots[index].name.data, roots[index].name.len);
        name_utf8[roots[index].name.len] = '\0';
        if (transfer->work.import.dest_mode == REX_WIRE_TRANSFER_MODE_EXACT) {
            rex_size leaf_len;
            const char *leaf = rt_leaf(destination_utf8, &leaf_len);

            free(name_utf8);
            name_utf8 = (char *)malloc(leaf_len + 1U);
            if (name_utf8 == NULL) {
                free(destination_utf8);
                rex_transfer_free(transfer);
                return REX_ERR_NOMEM;
            }
            memcpy(name_utf8, leaf, leaf_len);
            name_utf8[leaf_len] = '\0';
        }
        if (
            !rt_component_valid(name_utf8, 1)
#if defined(REX_PLATFORM_OS2)
            || rt_reserved_name(name_utf8)
#endif
        ) {
            free(name_utf8);
            free(destination_utf8);
            rt_fail(
                transfer,
                "invalid_input",
                "transfer_destination_unsupported",
                "transfer root name cannot be represented",
                1
            );
            return rt_open_result(transfer, out, err);
        }
        if (rt_root_name_duplicate(transfer, name_utf8, index)) {
            free(name_utf8);
            free(destination_utf8);
            rt_fail(
                transfer,
                "conflict",
                "transfer_destination_exists",
                "duplicate transfer source root",
                1
            );
            return rt_open_result(transfer, out, err);
        }
        if (rt_utf8_to_local(transfer, name_utf8, &name_local, NULL) != REX_OK) {
            free(name_utf8);
            free(destination_utf8);
            return rt_open_result(transfer, out, err);
        }
        length = strlen(destination_local) + strlen(name_local) + 3U;
        root_path = (char *)malloc(length);
        if (root_path == NULL) {
            free(name_utf8);
            free(name_local);
            free(destination_utf8);
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        if (transfer->work.import.dest_mode == REX_WIRE_TRANSFER_MODE_EXACT) {
            rex_text path_text;
            rex_text_init(&path_text, root_path, length);
            if (!rex_text_append(&path_text, destination_local)) {
                free(root_path);
                free(name_utf8);
                free(name_local);
                free(destination_utf8);
                rex_transfer_free(transfer);
                return REX_ERR_INTERNAL;
            }
        } else {
            rex_text path_text;
            rex_text_init(&path_text, root_path, length);
            if (!rex_text_append(&path_text, destination_local)
                || !rex_text_append_char(&path_text, rt_separator())
                || !rex_text_append(&path_text, name_local)) {
                free(root_path);
                free(name_utf8);
                free(name_local);
                free(destination_utf8);
                rex_transfer_free(transfer);
                return REX_ERR_INTERNAL;
            }
        }
        if ((rex_u64)strlen(root_path) > limits->max_path_bytes) {
            free(root_path);
            free(name_utf8);
            free(name_local);
            free(destination_utf8);
            rt_fail(
                transfer,
                "resource_exhausted",
                "transfer_limit_exceeded",
                "transfer destination path exceeds max_path_bytes",
                1
            );
            return rt_open_result(transfer, out, err);
        }
        if (index > 0U) {
            unsigned other;

            for (other = 0U; other < index; ++other) {
                if (rex_fs_path_overlap(root_path, transfer->roots[other].local_path)) {
                    free(root_path);
                    free(name_utf8);
                    free(name_local);
                    free(destination_utf8);
                    rt_fail(
                        transfer,
                        "conflict",
                        "transfer_destination_exists",
                        "transfer destination roots overlap",
                        1
                    );
                    return rt_open_result(transfer, out, err);
                }
            }
        }
        transfer->roots[index].local_path = root_path;
        transfer->roots[index].name_utf8 = (char *)malloc(strlen(name_utf8) + 1U);
        if (transfer->roots[index].name_utf8 == NULL) {
            free(name_utf8);
            free(name_local);
            free(destination_utf8);
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        strcpy(transfer->roots[index].name_utf8, name_utf8);
        transfer->roots[index].name_local = name_local;
        transfer->root_plan[index] = transfer->roots[index].name_utf8;
        free(name_utf8);
    }
    /* Same-instance source/destination overlap. */
    {
        rex_size endpoint_len = strlen(daemon_id) + strlen(instance) + 2U;

        endpoint = (char *)malloc(endpoint_len);
        if (endpoint == NULL) {
            free(destination_utf8);
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        {
            rex_text endpoint_text;
            rex_text_init(&endpoint_text, endpoint, endpoint_len);
            if (!rex_text_append(&endpoint_text, daemon_id)
                || !rex_text_append_char(&endpoint_text, '/')
                || !rex_text_append(&endpoint_text, instance)) {
                free(endpoint);
                free(destination_utf8);
                rex_transfer_free(transfer);
                return REX_ERR_INTERNAL;
            }
        }
        if (open->source_endpoint_id.len == strlen(endpoint)
            && memcmp(open->source_endpoint_id.data, endpoint, strlen(endpoint)) == 0) {
            for (index = 0U; index < transfer->root_count; ++index) {
                rex_wire_Root *roots = (rex_wire_Root *)open->roots.items;
                char *source_local = NULL;
                unsigned other;

                char *source_utf8 = NULL;

                if (!roots[index].has_source_path) {
                    free(endpoint);
                    free(destination_utf8);
                    rt_fail(
                        transfer,
                        "invalid_input",
                        "bad_request",
                        "same-instance transfer source path is missing",
                        1
                    );
                    return rt_open_result(transfer, out, err);
                }
                if (!rex_utf8_valid(
                        (const rex_u8 *)roots[index].source_path.data,
                        roots[index].source_path.len
                    )) {
                    free(endpoint);
                    free(destination_utf8);
                    rt_fail(
                        transfer,
                        "invalid_input",
                        "transfer_source_unsupported",
                        "same-instance transfer source path is not valid UTF-8",
                        1
                    );
                    return rt_open_result(transfer, out, err);
                }
                source_utf8 = (char *)malloc(roots[index].source_path.len + 1U);
                if (source_utf8 == NULL) {
                    free(endpoint);
                    free(destination_utf8);
                    rex_transfer_free(transfer);
                    return REX_ERR_NOMEM;
                }
                memcpy(source_utf8, roots[index].source_path.data, roots[index].source_path.len);
                source_utf8[roots[index].source_path.len] = '\0';
                if (!rt_path_absolute(source_utf8)) {
                    free(source_utf8);
                    free(endpoint);
                    free(destination_utf8);
                    rt_fail(
                        transfer,
                        "invalid_input",
                        "transfer_path_not_absolute",
                        "same-instance transfer source path is not absolute",
                        1
                    );
                    return rt_open_result(transfer, out, err);
                }
                if (rt_utf8_to_local(transfer, source_utf8, &source_local, NULL) != REX_OK) {
                    free(source_utf8);
                    free(source_local);
                    free(endpoint);
                    free(destination_utf8);
                    return rt_open_result(transfer, out, err);
                }
                free(source_utf8);
                for (other = 0U; other < transfer->root_count; ++other) {
                    if (rex_fs_path_overlap(source_local, transfer->roots[other].local_path)) {
                        free(source_local);
                        free(endpoint);
                        free(destination_utf8);
                        rt_fail(
                            transfer,
                            "conflict",
                            "transfer_destination_exists",
                            "transfer source and destination roots overlap",
                            1
                        );
                        return rt_open_result(transfer, out, err);
                    }
                }
                free(source_local);
            }
        }
        free(endpoint);
    }
    {
        rex_size reserve = 8192U;
        for (index = 0U; index < transfer->root_count; ++index) {
            rex_size length;
            if (rt_local_to_utf8(
                    transfer,
                    transfer->roots[index].local_path,
                    &transfer->roots[index].side.import.path_utf8,
                    err
                )
                != REX_OK) {
                free(destination_utf8);
                return rt_open_result(transfer, out, err);
            }
            length = strlen(transfer->roots[index].side.import.path_utf8);
            if ((rex_u64)length > transfer->limits.max_path_bytes) {
                free(destination_utf8);
                rt_fail(
                    transfer,
                    "resource_exhausted",
                    "transfer_limit_exceeded",
                    "transfer destination path exceeds max_path_bytes",
                    1
                );
                return rt_open_result(transfer, out, err);
            }
            if (length > REX_SIZE_MAX - 16U || reserve > REX_SIZE_MAX - length - 16U) {
                free(destination_utf8);
                rex_transfer_free(transfer);
                rex_error_set(err, REX_ERR_NOMEM, "transfer terminal capacity overflow");
                return REX_ERR_NOMEM;
            }
            reserve += length + 16U;
        }
        /* The frame limit bounds useful reserve. An unencodable terminal
           aborts the stream without rewriting the destination facts. */
        if (transfer->limits.max_envelope_bytes != 0U
            && (rex_u64)reserve > transfer->limits.max_envelope_bytes)
            reserve = (rex_size)transfer->limits.max_envelope_bytes;
        if (rex_buf_reserve(&transfer->pending_body, reserve, err) != REX_OK) {
            free(destination_utf8);
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
    }
    if (!transfer->work.import.create_parent) {
        rex_result parent_result = rt_import_ensure_parent(
            transfer,
            destination_local,
            transfer->work.import.create_parent
        );

        if (parent_result != REX_OK) {
            free(destination_utf8);
            *out = transfer;
            return rt_operation_result(transfer, parent_result, "destination_prepare", err);
        }
    }
    /* Parent creation is deferred to the first root/entry when create_parent. */
    {
        rex_wire_TransferAccept accept;
        rex_str *plan;
        const char *resolved_utf8;
        rex_result result;

        plan = (rex_str *)rt_alloc(transfer, transfer->root_count * sizeof(rex_str));
        if (plan == NULL) {
            free(destination_utf8);
            rex_transfer_free(transfer);
            return REX_ERR_NOMEM;
        }
        for (index = 0U; index < transfer->root_count; ++index)
            plan[index] = rt_str(transfer->root_plan[index]);
        resolved_utf8 = transfer->root_count == 1U ? transfer->roots[0].side.import.path_utf8
                                                   : destination_utf8;
        memset(&accept, 0, sizeof(accept));
        accept.destination_mode = transfer->work.import.dest_mode;
        accept.resolved_destination = rt_str(resolved_utf8);
        accept.root_plan.items = plan;
        accept.root_plan.count = transfer->root_count;
        accept.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
        rex_buf_clear(&transfer->pending_body);
        result = rex_wire_TransferAccept_write(
            &transfer->pending_body,
            &accept,
            transfer->protocol_minor,
            err
        );
        if (result != REX_OK) {
            free(destination_utf8);
            rex_transfer_free(transfer);
            return result;
        }
        transfer->pending_active = 1;
        transfer->pending_kind = REX_MSG_TRANSFER_ACCEPT;
        transfer->pending_data = NULL;
        transfer->pending_len = transfer->pending_body.len;
    }
    free(destination_utf8);
    return rt_open_result(transfer, out, err);
}
