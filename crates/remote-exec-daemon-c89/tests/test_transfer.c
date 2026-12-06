#include "rex/rex_transfer.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_wire.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rex/rex_fs.h"
#include "rex/rex_platform.h"

static int fail_error_encoding;
static int fail_complete_encoding;
static int forbid_allocations;
static unsigned forbidden_allocations;
static rex_size fail_malloc_size;
static unsigned fail_malloc_count;
static int fail_entry_decode;
static int fail_peer_decode;
static unsigned close_calls;
static int fail_close;
static unsigned close_dir_calls;
static int fail_close_dir;
static unsigned read_calls;
static unsigned fail_read_call;
static unsigned injected_write_calls;
static int fail_after_write_prefix;
static int fail_growth_read;
static unsigned unlink_calls;
static unsigned fail_unlink_call;
static const char *fail_mkdir_path;
static const char *fail_open_path;
static const char *fail_rmdir_path;
static unsigned mkdir_calls;
static int fail_chmod;
static int fail_readdir;
static int fail_readdir_missing;
static unsigned error_encodes;

static void reset_fault_state(void)
{
    fail_error_encoding = 0;
    fail_complete_encoding = 0;
    forbid_allocations = 0;
    forbidden_allocations = 0U;
    fail_malloc_size = 0U;
    fail_malloc_count = 0U;
    fail_entry_decode = 0;
    fail_peer_decode = 0;
    close_calls = 0U;
    fail_close = 0;
    close_dir_calls = 0U;
    fail_close_dir = 0;
    read_calls = 0U;
    fail_read_call = 0U;
    injected_write_calls = 0U;
    fail_after_write_prefix = 0;
    fail_growth_read = 0;
    unlink_calls = 0U;
    fail_unlink_call = 0U;
    fail_mkdir_path = NULL;
    fail_open_path = NULL;
    fail_rmdir_path = NULL;
    mkdir_calls = 0U;
    fail_chmod = 0;
    fail_readdir = 0;
    fail_readdir_missing = 0;
    error_encodes = 0U;
}

#define RUN_TEST(test) \
    do { \
        reset_fault_state(); \
        test(); \
    } while (0)

static int bytes_contain(rex_extensions, const char *);
static rex_result test_write_error(rex_buf *, const rex_wire_ErrorReply *, rex_u16, rex_error *);
static rex_result
test_write_complete(rex_buf *, const rex_wire_TransferComplete *, rex_u16, rex_error *);
static void *test_malloc(size_t);
static void *test_calloc(size_t, size_t);
static void *test_realloc(void *, size_t);
static void *test_arena_alloc(rex_arena *, rex_size, rex_size, rex_error *);
static rex_result
test_entry_decode(rex_view, rex_wire_EntryStart *, rex_arena *, rex_u16, rex_error *);
static rex_result
test_peer_decode(rex_view, rex_wire_ErrorReply *, rex_arena *, rex_u16, rex_error *);
static void decode_error(rex_transfer *, rex_wire_ErrorReply *, rex_arena *, const char *);
static rex_result test_close(rex_fs_file *, rex_fs_error *);
static rex_result test_close_dir(rex_fs_dir *, rex_fs_error *);
static rex_result fs_failure(rex_fs_error *);
static rex_result test_read(rex_fs_file *, void *, rex_size, rex_size *, rex_fs_error *);
static rex_result test_write(rex_fs_file *, const void *, rex_size, rex_size *, rex_fs_error *);
static rex_result test_unlink(const char *, rex_fs_error *);
static rex_result test_rmdir(const char *, rex_fs_error *);
static rex_result
test_readdir(rex_fs_dir *, char *, rex_size, rex_fs_meta *, int *, rex_fs_error *);
static rex_result test_mkdir(const char *, rex_u32, rex_fs_error *);
static rex_result test_open_write(const char *, rex_fs_file **, rex_fs_error *);
static rex_result test_chmod(const char *, rex_u32, rex_fs_error *);
static rex_u32 ample_window(void *, rex_u32);

/* Fixture helpers are defined before the fault-injection #defines below so
   they bind to the real rex_fs implementation. Shared test code uses only
   these rex_fs-backed operations. */
static unsigned fixture_counter;

static int fixture_mkdir(const char *path)
{
    rex_fs_error err;

    rex_fs_error_clear(&err);
    return rex_fs_mkdir(path, 0755U, &err) == REX_OK ? 0 : -1;
}

static int fixture_rmdir(const char *path)
{
    rex_fs_error err;

    rex_fs_error_clear(&err);
    return rex_fs_rmdir(path, &err) == REX_OK ? 0 : -1;
}

static int fixture_remove(const char *path)
{
    rex_fs_error err;

    rex_fs_error_clear(&err);
    return rex_fs_unlink(path, &err) == REX_OK ? 0 : -1;
}

static int fixture_symlink(const char *target, const char *path)
{
    rex_fs_error err;

    rex_fs_error_clear(&err);
    return rex_fs_symlink(target, path, &err) == REX_OK ? 0 : -1;
}

static int fixture_has_symlinks(void)
{
#if defined(REX_PLATFORM_OS2)
    return 0;
#else
    return 1;
#endif
}

static int fixture_tempdir(char *path, rex_size capacity)
{
    char base[512];
    unsigned attempt;

    if (rex_fs_realpath(".", base, sizeof(base), NULL) != REX_OK)
        return -1;
    for (attempt = 0U; attempt < 100U; ++attempt) {
        int length = snprintf(path, (size_t)capacity, "%s/rex-fs-%u", base, fixture_counter++);

        if (length <= 0 || (rex_size)length >= capacity)
            return -1;
        if (fixture_mkdir(path) == 0)
            return 0;
    }
    return -1;
}

static rex_fs_file *fixture_open_write(const char *path)
{
    rex_fs_file *file = NULL;
    rex_fs_error err;

    rex_fs_error_clear(&err);
    return rex_fs_open_write(path, &file, &err) == REX_OK ? file : NULL;
}

static rex_fs_file *fixture_open_read(const char *path)
{
    rex_fs_file *file = NULL;
    rex_fs_error err;

    rex_fs_error_clear(&err);
    return rex_fs_open_read(path, &file, &err) == REX_OK ? file : NULL;
}

static int fixture_write(rex_fs_file *file, const void *data, rex_size len)
{
    rex_size written = 0U;
    rex_fs_error err;

    rex_fs_error_clear(&err);
    return rex_fs_write(file, data, len, &written, &err) == REX_OK && written == len ? 0 : -1;
}

static int fixture_read(rex_fs_file *file, void *data, rex_size capacity, rex_size *got)
{
    rex_fs_error err;

    rex_fs_error_clear(&err);
    return rex_fs_read(file, data, capacity, got, &err) == REX_OK ? 0 : -1;
}

static void fixture_close(rex_fs_file *file)
{
    rex_fs_error err;

    rex_fs_error_clear(&err);
    (void)rex_fs_close_file(file, &err);
}

static int fixture_create_file(const char *path)
{
    rex_fs_file *file = fixture_open_write(path);

    if (file == NULL)
        return -1;
    fixture_close(file);
    return 0;
}

static int fixture_write_file(const char *path, const void *data, rex_size len)
{
    rex_fs_file *file = fixture_open_write(path);
    int result;

    if (file == NULL)
        return -1;
    result = fixture_write(file, data, len);
    fixture_close(file);
    return result;
}

static int fixture_read_file(const char *path, void *data, rex_size capacity, rex_size *got)
{
    rex_fs_file *file = fixture_open_read(path);
    int result;

    if (got != NULL)
        *got = 0U;
    if (file == NULL)
        return -1;
    result = fixture_read(file, data, capacity, got);
    fixture_close(file);
    return result;
}

static int fixture_exists(const char *path)
{
    rex_fs_meta meta;
    rex_fs_error err;

    rex_fs_error_clear(&err);
    return rex_fs_stat(path, &meta, &err) == REX_OK;
}

/* Allocation injection in transfer.c covers the direct POSIX conversion
   path; the OS/2 encoding layer allocates in its own translation unit. */
static int fixture_allocation_injection(void)
{
#if defined(REX_PLATFORM_OS2)
    return 0;
#else
    return 1;
#endif
}

/* POSIX compares local names as UTF-8.  OS/2 maps arbitrary local bytes
   through the active codepage, so a lone 0xFF is a valid local name. */
static int fixture_local_encoding_strict(void)
{
#if defined(REX_PLATFORM_OS2)
    return 0;
#else
    return 1;
#endif
}

static char fixture_separator(void)
{
#if defined(REX_PLATFORM_OS2)
    return '\\';
#else
    return '/';
#endif
}

/* Paths produced by different layers may mix separators and, on OS/2,
   differ in case. Compare after normalizing separators through the
   production name identity rule. */
static int fixture_paths_equal(const char *left, const char *right)
{
    char a[1024];
    char b[1024];
    rex_size index;

    if (left == NULL || right == NULL || strlen(left) >= sizeof(a) || strlen(right) >= sizeof(b))
        return 0;
    for (index = 0U; left[index] != '\0'; ++index)
        a[index] = left[index] == '\\' ? '/' : left[index];
    a[index] = '\0';
    for (index = 0U; right[index] != '\0'; ++index)
        b[index] = right[index] == '\\' ? '/' : right[index];
    b[index] = '\0';
    return rex_fs_name_equal(a, b);
}

/* Only this included implementation sees the injections. Real codecs and FS
   operations remain available to the wrappers and fixture setup below. */
#define rex_wire_ErrorReply_write test_write_error
#define rex_wire_TransferComplete_write test_write_complete
#define rex_wire_EntryStart_decode test_entry_decode
#define rex_wire_ErrorReply_decode test_peer_decode
#define malloc test_malloc
#define calloc test_calloc
#define realloc test_realloc
#define rex_arena_alloc test_arena_alloc
#define rex_fs_close_file test_close
#define rex_fs_close_dir test_close_dir
#define rex_fs_read test_read
#define rex_fs_write test_write
#define rex_fs_unlink test_unlink
#define rex_fs_rmdir test_rmdir
#define rex_fs_readdir test_readdir
#define rex_fs_mkdir test_mkdir
#define rex_fs_open_write test_open_write
#define rex_fs_chmod test_chmod
#include "../src/runtime/transfer.c"
#undef rex_wire_ErrorReply_write
#undef rex_wire_TransferComplete_write
#undef rex_wire_EntryStart_decode
#undef rex_wire_ErrorReply_decode
#undef malloc
#undef calloc
#undef realloc
#undef rex_arena_alloc
#undef rex_fs_close_file
#undef rex_fs_close_dir
#undef rex_fs_read
#undef rex_fs_write
#undef rex_fs_unlink
#undef rex_fs_rmdir
#undef rex_fs_readdir
#undef rex_fs_mkdir
#undef rex_fs_open_write
#undef rex_fs_chmod

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            exit(1); \
        } \
    } while (0)

static void check_snapshot(const rex_wire_TransferComplete *value)
{
    CHECK(value->committed_roots.count == 0U || value->committed_roots.items != NULL);
    CHECK(value->warnings.count == 0U || value->warnings.items != NULL);
    CHECK(value->committed_roots.count <= RT_MAX_ROOTS);
    CHECK(value->warnings.count <= RT_MAX_WARNINGS + 1U);
}

static rex_result
test_write_error(rex_buf *out, const rex_wire_ErrorReply *value, rex_u16 minor, rex_error *err)
{
    ++error_encodes;
    if (value->has_transfer_result
        && value->transfer_result.outcome.kind == REX_WIRE_TRANSFER_OUTCOME_KIND_SNAPSHOT)
        check_snapshot(&value->transfer_result.outcome.value.as_snapshot);
    if (fail_error_encoding == 1
        || (fail_error_encoding == 2 && value->has_transfer_result
            && value->transfer_result.outcome.kind == REX_WIRE_TRANSFER_OUTCOME_KIND_SNAPSHOT)) {
        rex_error_set(err, REX_ERR_NOMEM, "injected error encoding failure");
        return REX_ERR_NOMEM;
    }
    if (forbid_allocations)
        CHECK(rex_wire_ErrorReply_size(value, minor) <= out->cap);
    return rex_wire_ErrorReply_write(out, value, minor, err);
}

static rex_result test_write_complete(
    rex_buf *out,
    const rex_wire_TransferComplete *value,
    rex_u16 minor,
    rex_error *err
)
{
    check_snapshot(value);
    if (fail_complete_encoding) {
        rex_error_set(err, REX_ERR_NOMEM, "injected completion encoding failure");
        return REX_ERR_NOMEM;
    }
    if (forbid_allocations)
        CHECK(rex_wire_TransferComplete_size(value, minor) <= out->cap);
    return rex_wire_TransferComplete_write(out, value, minor, err);
}

static void *test_malloc(size_t size)
{
    if (forbid_allocations) {
        ++forbidden_allocations;
        return NULL;
    }
    if (fail_malloc_count != 0U && size == fail_malloc_size) {
        --fail_malloc_count;
        return NULL;
    }
    return malloc(size);
}

static void *test_calloc(size_t count, size_t size)
{
    if (forbid_allocations) {
        ++forbidden_allocations;
        return NULL;
    }
    return calloc(count, size);
}

static void *test_realloc(void *data, size_t size)
{
    if (forbid_allocations) {
        ++forbidden_allocations;
        return NULL;
    }
    return realloc(data, size);
}

static void *test_arena_alloc(rex_arena *arena, rex_size size, rex_size align, rex_error *err)
{
    if (forbid_allocations) {
        ++forbidden_allocations;
        return NULL;
    }
    return rex_arena_alloc(arena, size, align, err);
}

static rex_result test_entry_decode(
    rex_view body,
    rex_wire_EntryStart *out,
    rex_arena *arena,
    rex_u16 minor,
    rex_error *err
)
{
    if (fail_entry_decode) {
        rex_error_set(err, REX_ERR_NOMEM, "injected entry decoding failure");
        return REX_ERR_NOMEM;
    }
    return rex_wire_EntryStart_decode(body, out, arena, minor, err);
}

static rex_result test_peer_decode(
    rex_view body,
    rex_wire_ErrorReply *out,
    rex_arena *arena,
    rex_u16 minor,
    rex_error *err
)
{
    if (fail_peer_decode) {
        rex_error_set(err, REX_ERR_NOMEM, "injected peer error decoding failure");
        return REX_ERR_NOMEM;
    }
    return rex_wire_ErrorReply_decode(body, out, arena, minor, err);
}

static rex_result fs_failure(rex_fs_error *err)
{
    if (err != NULL) {
        err->reason = REX_FS_REASON_OTHER;
        err->domain = REX_FS_NATIVE_ERRNO;
        err->native = EIO;
    }
    return REX_ERR_IO;
}

static rex_result test_close_dir(rex_fs_dir *dir, rex_fs_error *err)
{
    rex_result result = rex_fs_close_dir(dir, err);

    if (dir != NULL) {
        ++close_dir_calls;
        if (fail_close_dir)
            return fs_failure(err);
    }
    return result;
}

static rex_result test_readdir(
    rex_fs_dir *dir,
    char *name,
    rex_size capacity,
    rex_fs_meta *meta,
    int *has_entry,
    rex_fs_error *err
)
{
    if (fail_readdir) {
        *has_entry = 0;
        if (err != NULL) {
            err->reason = fail_readdir_missing ? REX_FS_REASON_NOT_FOUND : REX_FS_REASON_OTHER;
            err->domain = REX_FS_NATIVE_ERRNO;
            err->native = fail_readdir_missing ? ENOENT : EIO;
        }
        return REX_ERR_IO;
    }
    return rex_fs_readdir(dir, name, capacity, meta, has_entry, err);
}

static rex_result test_close(rex_fs_file *file, rex_fs_error *err)
{
    rex_result result = rex_fs_close_file(file, err);
    if (file != NULL) {
        ++close_calls;
        if (fail_close)
            return fs_failure(err);
    }
    return result;
}

static rex_result
test_read(rex_fs_file *file, void *data, rex_size size, rex_size *got, rex_fs_error *err)
{
    ++read_calls;
    if ((fail_read_call != 0U && read_calls == fail_read_call)
        || (fail_growth_read && size == 1U)) {
        *got = 0U;
        return fs_failure(err);
    }
    return rex_fs_read(file, data, size, got, err);
}

static rex_result
test_write(rex_fs_file *file, const void *data, rex_size len, rex_size *written, rex_fs_error *err)
{
    if (fail_after_write_prefix) {
        if (++injected_write_calls == 1U)
            return rex_fs_write(file, data, 1U, written, err);
        *written = 0U;
        if (err != NULL) {
            err->reason = REX_FS_REASON_NO_SPACE;
            err->domain = REX_FS_NATIVE_ERRNO;
            err->native = ENOSPC;
        }
        return REX_ERR_IO;
    }
    return rex_fs_write(file, data, len, written, err);
}

static rex_result test_unlink(const char *path, rex_fs_error *err)
{
    ++unlink_calls;
    if (fail_unlink_call != 0U && unlink_calls == fail_unlink_call)
        return fs_failure(err);
    return rex_fs_unlink(path, err);
}

static rex_result test_rmdir(const char *path, rex_fs_error *err)
{
    if (fail_rmdir_path != NULL && strcmp(path, fail_rmdir_path) == 0)
        return fs_failure(err);
    return rex_fs_rmdir(path, err);
}

static rex_result test_mkdir(const char *path, rex_u32 mode, rex_fs_error *err)
{
    ++mkdir_calls;
    if (fail_mkdir_path != NULL && strcmp(path, fail_mkdir_path) == 0)
        return fs_failure(err);
    return rex_fs_mkdir(path, mode, err);
}

static rex_result test_open_write(const char *path, rex_fs_file **out, rex_fs_error *err)
{
    if (fail_open_path != NULL && strcmp(path, fail_open_path) == 0) {
        *out = NULL;
        return fs_failure(err);
    }
    return rex_fs_open_write(path, out, err);
}

static rex_result test_chmod(const char *path, rex_u32 mode, rex_fs_error *err)
{
    if (fail_chmod)
        return fs_failure(err);
    return rex_fs_chmod(path, mode, err);
}

typedef struct {
    int blocked;
    unsigned sent;
    rex_message_kind kind;
    unsigned completions;
} test_io;

static rex_result send_frame(
    void *ctx,
    rex_u32 stream_id,
    rex_message_kind kind,
    const void *data,
    rex_size len,
    rex_error *err
)
{
    test_io *io = (test_io *)ctx;

    REX_UNUSED(stream_id);
    REX_UNUSED(data);
    REX_UNUSED(len);
    REX_UNUSED(err);
    if (io->blocked)
        return REX_ERR_AGAIN;
    ++io->sent;
    io->kind = kind;
    if (kind == REX_MSG_TRANSFER_COMPLETE)
        ++io->completions;
    return REX_OK;
}

static rex_transfer *open_failed_export(test_io *state)
{
    rex_transfer *transfer = NULL;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ExportOpen open;

    memset(&io, 0, sizeof(io));
    io.ctx = state;
    io.send = send_frame;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = 512U;
    limits.max_entries = 64U;
    memset(&open, 0, sizeof(open));
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(
        rex_transfer_export_open(&transfer, &io, 1U, 0U, "daemon", "instance", &open, &limits, NULL)
        == REX_OK
    );
    CHECK(transfer != NULL);
    return transfer;
}

static rex_transfer *open_export_source(test_io *state, const char *source, rex_u64 max_path_bytes)
{
    rex_transfer *transfer = NULL;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ExportOpen open;
    rex_str sources[1];

    memset(&io, 0, sizeof(io));
    io.ctx = state;
    io.send = send_frame;
    io.window = ample_window;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = max_path_bytes;
    limits.max_entries = 64U;
    limits.max_archive_bytes = limits.max_entry_bytes = 1024U * 1024U;
    limits.max_envelope_bytes = 1024U * 1024U;
    sources[0] = rt_str(source);
    memset(&open, 0, sizeof(open));
    open.sources.items = sources;
    open.sources.count = 1U;
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(
        rex_transfer_export_open(&transfer, &io, 1U, 0U, "daemon", "instance", &open, &limits, NULL)
        == REX_OK
    );
    CHECK(transfer != NULL);
    return transfer;
}

static rex_transfer *
open_export_with_plan_bytes(test_io *state, const char *source, rex_u64 plan_bytes)
{
    rex_transfer *transfer = NULL;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ExportOpen open;
    rex_str source_item;
    rex_str exclude_items[RT_MAX_EXCLUDES];
    char *exclude_storage[RT_MAX_EXCLUDES];
    rex_u64 remaining;
    unsigned count = 0U;
    unsigned index;

    CHECK(plan_bytes >= strlen(source));
    remaining = plan_bytes - strlen(source);
    memset(exclude_storage, 0, sizeof(exclude_storage));
    while (remaining != 0U) {
        rex_size length = (rex_size)REX_MIN(remaining, (rex_u64)4095U);

        CHECK(count < RT_MAX_EXCLUDES);
        exclude_storage[count] = (char *)malloc(length + 1U);
        CHECK(exclude_storage[count] != NULL);
        memset(exclude_storage[count], 'x', length);
        exclude_storage[count][length] = '\0';
        exclude_items[count].data = exclude_storage[count];
        exclude_items[count].len = length;
        remaining -= length;
        ++count;
    }

    memset(&io, 0, sizeof(io));
    io.ctx = state;
    io.send = send_frame;
    io.window = ample_window;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = 4095U;
    limits.max_entries = 64U;
    limits.max_archive_bytes = limits.max_entry_bytes = 1024U * 1024U;
    limits.max_envelope_bytes = 1024U * 1024U;
    memset(&open, 0, sizeof(open));
    source_item = rt_str(source);
    open.sources.items = &source_item;
    open.sources.count = 1U;
    open.exclude.items = exclude_items;
    open.exclude.count = count;
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(
        rex_transfer_export_open(&transfer, &io, 1U, 0U, "daemon", "instance", &open, &limits, NULL)
        == REX_OK
    );
    CHECK(transfer != NULL);
    for (index = 0U; index < count; ++index)
        free(exclude_storage[index]);
    return transfer;
}

static void test_error_delivery(void)
{
    test_io io;
    rex_transfer *transfer;

    memset(&io, 0, sizeof(io));
    io.blocked = 1;
    transfer = open_failed_export(&io);
    CHECK(rex_transfer_failed(transfer));
    CHECK(!rex_transfer_finished(transfer));
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), NULL) == REX_OK);
    CHECK(rex_transfer_failed(transfer));
    CHECK(!rex_transfer_finished(transfer));
    CHECK(io.sent == 0U);
    io.blocked = 0;
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(2U)), NULL) == REX_OK);
    CHECK(io.sent == 1U);
    CHECK(io.kind == REX_MSG_ERROR);
    CHECK(rex_transfer_finished(transfer));
    CHECK(rex_transfer_failed(transfer));
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(3U)), NULL) == REX_OK);
    CHECK(io.sent == 1U);
    rex_transfer_abort(transfer);
    CHECK(rex_transfer_failed(transfer));
    rex_transfer_free(transfer);
}

static void test_unsendable_error(void)
{
    test_io io;
    rex_transfer *transfer;
    rex_error error;

    memset(&io, 0, sizeof(io));
    fail_error_encoding = 1;
    transfer = open_failed_export(&io);
    fail_error_encoding = 0;
    CHECK(rex_transfer_failed(transfer));
    CHECK(!rex_transfer_finished(transfer));
    CHECK(
        rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), &error)
        == REX_ERR_NOMEM
    );
    CHECK(error.code == REX_ERR_NOMEM);
    CHECK(io.sent == 0U);
    rex_transfer_free(transfer);
}

static void test_import_peer_error_encoding_failure(void)
{
    rex_transfer transfer;
    rex_wire_ErrorReply error;
    rex_buf body;
    rex_view view;

    memset(&transfer, 0, sizeof(transfer));
    transfer.side = RT_SIDE_IMPORT;
    transfer.phase = RT_PHASE_STREAM;
    rex_buf_init(&transfer.pending_body);
    rex_buf_init(&body);
    memset(&error, 0, sizeof(error));
    error.kind = rt_str("internal");
    error.code = rt_str("internal_error");
    error.message = rt_str("peer failed");
    CHECK(rex_wire_ErrorReply_write(&body, &error, 0U, NULL) == REX_OK);
    view.data = body.data;
    view.len = body.len;
    fail_error_encoding = 1;
    CHECK(rt_import_peer_error(&transfer, view, NULL) == REX_OK);
    fail_error_encoding = 0;
    CHECK(rex_transfer_failed(&transfer));
    CHECK(
        rex_transfer_flush(&transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), NULL)
        == REX_ERR_NOMEM
    );
    CHECK(!rex_transfer_finished(&transfer));
    rex_buf_free(&transfer.pending_body);
    rex_buf_free(&body);
}

static void test_completion_delivery(void)
{
    rex_transfer transfer;
    test_io io;

    memset(&transfer, 0, sizeof(transfer));
    memset(&io, 0, sizeof(io));
    io.blocked = 1;
    transfer.side = RT_SIDE_IMPORT;
    transfer.phase = RT_PHASE_STREAM;
    transfer.io.ctx = &io;
    transfer.io.send = send_frame;
    rex_buf_init(&transfer.pending_body);
    rt_queue_complete(&transfer, 0U, 0U, 0U, 0U, REX_WIRE_DESTINATION_STATE_MERGED);
    CHECK(!rex_transfer_finished(&transfer));
    CHECK(!rex_transfer_failed(&transfer));
    CHECK(rex_transfer_flush(&transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), NULL) == REX_OK);
    CHECK(io.sent == 0U);
    io.blocked = 0;
    CHECK(rex_transfer_flush(&transfer, 65536U, rex_time_from_ms((rex_u64)(3U)), NULL) == REX_OK);
    CHECK(io.sent == 1U);
    CHECK(io.kind == REX_MSG_TRANSFER_COMPLETE);
    CHECK(rex_transfer_finished(&transfer));
    CHECK(!rex_transfer_failed(&transfer));
    rex_transfer_abort(&transfer);
    CHECK(transfer.outcome == RT_OUTCOME_COMPLETE);
    rex_buf_free(&transfer.pending_body);
}

static void test_peer_failure_during_completion(void)
{
    unsigned importing;

    for (importing = 0U; importing < 2U; ++importing) {
        rex_transfer transfer;
        test_io io;
        rex_wire_ErrorReply error;
        rex_buf body;
        rex_buf input;
        rex_view view;

        memset(&transfer, 0, sizeof(transfer));
        memset(&io, 0, sizeof(io));
        memset(&error, 0, sizeof(error));
        transfer.side = importing ? RT_SIDE_IMPORT : RT_SIDE_EXPORT;
        transfer.phase = RT_PHASE_STREAM;
        transfer.io.ctx = &io;
        transfer.io.send = send_frame;
        rex_buf_init(&transfer.pending_body);
        rex_buf_init(&body);
        rex_buf_init(&input);
        rt_queue_complete(&transfer, 0U, 0U, 0U, 0U, REX_WIRE_DESTINATION_STATE_MERGED);
        error.kind = rt_str("internal");
        error.code = rt_str("internal_error");
        error.message = rt_str("peer failed");
        CHECK(rex_wire_ErrorReply_write(&body, &error, 0U, NULL) == REX_OK);
        view.data = body.data;
        view.len = body.len;
        CHECK(rex_envelope_encode(&input, REX_MSG_ERROR, view, NULL) == REX_OK);
        CHECK(
            rex_transfer_process(&transfer, &input, 4U, rex_time_from_ms((rex_u64)(1U)), NULL)
            == REX_OK
        );
        CHECK(input.len == 0U);
        CHECK(rex_transfer_failed(&transfer));
        CHECK(
            rex_transfer_flush(&transfer, 65536U, rex_time_from_ms((rex_u64)(2U)), NULL) == REX_OK
        );
        CHECK(rex_transfer_finished(&transfer));
        CHECK(rex_transfer_failed(&transfer));
        /* Import replies with its partial snapshot; Export stops sending. */
        CHECK(io.sent == importing);
        if (importing)
            CHECK(io.kind == REX_MSG_ERROR);
        rex_buf_free(&transfer.pending_body);
        rex_buf_free(&body);
        rex_buf_free(&input);
    }
}

static void test_completion_timeout(void)
{
    rex_transfer transfer;
    test_io io;
    rex_wire_ErrorReply error;
    rex_arena arena;
    rex_view body;

    memset(&transfer, 0, sizeof(transfer));
    memset(&io, 0, sizeof(io));
    transfer.side = RT_SIDE_IMPORT;
    transfer.phase = RT_PHASE_STREAM;
    transfer.io.ctx = &io;
    transfer.io.send = send_frame;
    transfer.deadline = rex_time_from_ms(100U);
    rex_buf_init(&transfer.pending_body);
    rt_queue_complete(&transfer, 0U, 0U, 0U, 0U, REX_WIRE_DESTINATION_STATE_MERGED);
    CHECK(rex_transfer_expire(&transfer, rex_time_from_ms((rex_u64)(99U)), NULL) == REX_OK);
    CHECK(!rex_transfer_failed(&transfer));
    CHECK(rex_transfer_expire(&transfer, rex_time_from_ms((rex_u64)(100U)), NULL) == REX_OK);
    CHECK(rex_transfer_failed(&transfer));
    CHECK(!rex_transfer_finished(&transfer));
    rex_arena_init(&arena);
    body.data = transfer.pending_body.data;
    body.len = transfer.pending_body.len;
    CHECK(rex_wire_ErrorReply_decode(body, &error, &arena, 0U, NULL) == REX_OK);
    CHECK(error.code.len == strlen("request_timeout"));
    CHECK(memcmp(error.code.data, "request_timeout", error.code.len) == 0);
    rex_arena_reset(&arena);
    CHECK(rex_transfer_flush(&transfer, 65536U, rex_time_from_ms((rex_u64)(100U)), NULL) == REX_OK);
    CHECK(io.sent == 1U);
    CHECK(io.kind == REX_MSG_ERROR);
    CHECK(rex_transfer_finished(&transfer));
    CHECK(rex_transfer_failed(&transfer));
    rex_buf_free(&transfer.pending_body);
}

static rex_transfer *import_destination(
    const char *destination,
    unsigned policy,
    rex_wire_TransferOverwrite overwrite,
    rex_wire_TransferMode mode,
    rex_wire_RootKind root_kind
)
{
    rex_transfer *transfer = NULL;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ImportOpen open;
    rex_wire_Root root;

    memset(&io, 0, sizeof(io));
    io.send = send_frame;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = 4095U;
    limits.max_entries = 64U;
    limits.max_archive_bytes = limits.max_entry_bytes = 1024U * 1024U;
    limits.max_envelope_bytes = 1024U * 1024U;
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = rt_str("source");
    root.kind = root_kind;
    open.transfer_id = rt_str("symlink-test");
    open.destination = rt_str(destination);
    open.mode = mode;
    open.overwrite = overwrite;
    open.create_parent = REX_TRUE;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    open.has_destination_symlink_mode = policy != 0U;
    open.destination_symlink_mode = policy;
    CHECK(
        rex_transfer_import_open(
            &transfer,
            &io,
            1U,
            policy == 0U ? 0U : 1U,
            "daemon",
            "instance",
            &open,
            &limits,
            NULL
        )
        == REX_OK
    );
    CHECK(transfer != NULL);
    return transfer;
}

static void check_import_error(rex_transfer *transfer, const char *code)
{
    rex_wire_ErrorReply error;
    rex_arena arena;
    rex_view body;

    CHECK(rex_transfer_failed(transfer));
    CHECK(transfer->pending_kind == REX_MSG_ERROR);
    rex_arena_init(&arena);
    body.data = transfer->pending_body.data;
    body.len = transfer->pending_body.len;
    CHECK(
        rex_wire_ErrorReply_decode(body, &error, &arena, transfer->protocol_minor, NULL) == REX_OK
    );
    if (error.code.len != strlen(code) || memcmp(error.code.data, code, error.code.len) != 0)
        fprintf(
            stderr,
            "expected transfer error %s, got %.*s\n",
            code,
            (int)error.code.len,
            error.code.data
        );
    CHECK(error.code.len == strlen(code));
    CHECK(memcmp(error.code.data, code, error.code.len) == 0);
    if (strcmp(code, "internal_error") == 0) {
        CHECK(error.has_system && error.system.has_os_code);
#if defined(REX_PLATFORM_POSIX)
        CHECK(error.system.os_code == ENOENT || error.system.os_code == ELOOP);
#endif
        CHECK(bytes_contain(error.details, "errno"));
    }
    CHECK(!transfer->work.import.destination_changed);
    CHECK(transfer->bytes == 0U);
    CHECK(error.has_transfer_result);
    CHECK(error.transfer_result.outcome.kind == REX_WIRE_TRANSFER_OUTCOME_KIND_SNAPSHOT);
    CHECK(error.transfer_result.outcome.value.as_snapshot.committed_roots.count == 0U);
    rex_arena_reset(&arena);
}

static void test_destination_symlink_policy(void)
{
    char directory[200];
    char target[256];
    char link[256];
    rex_fs_meta meta;
    rex_wire_RootStart start;
    rex_wire_EntryStart entry;
    rex_transfer *transfer;
    char data[8];
    unsigned policy;
    unsigned overwrite;
    unsigned dangling;

    if (!fixture_has_symlinks())
        return;
    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(target, sizeof(target), "%s/actual", directory);
    snprintf(link, sizeof(link), "%s/link", directory);
    for (policy = 0U; policy <= 2U; ++policy) {
        for (overwrite = 1U; overwrite <= 3U; ++overwrite) {
            for (dangling = 0U; dangling < 2U; ++dangling) {
                if (!dangling)
                    CHECK(fixture_write_file(target, "old", 3U) == 0);
                CHECK(fixture_symlink("actual", link) == 0);
                transfer = import_destination(
                    link,
                    policy,
                    overwrite,
                    REX_WIRE_TRANSFER_MODE_EXACT,
                    REX_WIRE_ROOT_KIND_FILE
                );
                if (policy == REX_WIRE_TRANSFER_DESTINATION_SYMLINK_MODE_FOLLOW
                    && (overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL || dangling)) {
                    check_import_error(
                        transfer,
                        overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL
                            ? "transfer_destination_exists"
                            : "internal_error"
                    );
                } else {
                    CHECK(!rex_transfer_failed(transfer));
                    CHECK(strcmp(transfer->root_plan[0], policy == 1U ? "actual" : "link") == 0);
                    memset(&start, 0, sizeof(start));
                    start.name = rt_str(transfer->root_plan[0]);
                    CHECK(rt_import_root_start(transfer, &start) == REX_OK);
                    memset(&entry, 0, sizeof(entry));
                    entry.rel_path = rt_str("");
                    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
                    entry.size = 3U;
                    CHECK(
                        (rt_import_begin_entry(transfer, &entry) != REX_OK)
                        == (overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL)
                    );
                    if (overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL) {
                        check_import_error(transfer, "transfer_destination_exists");
                    } else {
                        rex_view body;
                        rex_size got = 0U;
                        body.data = (const rex_u8 *)"new";
                        body.len = 3U;
                        CHECK(rt_import_write_data(transfer, body) == REX_OK);
                        CHECK(rt_import_end_entry(transfer) == REX_OK);
                        CHECK(!rex_transfer_failed(transfer));
                        CHECK(fixture_read_file(link, data, sizeof(data), &got) == 0);
                        CHECK(got == 3U && memcmp(data, "new", 3U) == 0);
                    }
                }
                CHECK(rex_fs_lstat(link, &meta, NULL) == REX_OK);
                CHECK(
                    (meta.kind == REX_FS_KIND_SYMLINK)
                    == (policy == 1U || overwrite == REX_WIRE_TRANSFER_OVERWRITE_FAIL)
                );
                if (!dangling) {
                    rex_size got = 0U;
                    CHECK(fixture_read_file(target, data, sizeof(data), &got) == 0);
                    CHECK(got == 3U);
                    CHECK(memcmp(data, policy == 1U && overwrite != 1U ? "new" : "old", 3U) == 0);
                    CHECK(fixture_remove(target) == 0);
                } else {
                    CHECK(!fixture_exists(target));
                }
                rex_transfer_free(transfer);
                CHECK(fixture_remove(link) == 0);
            }
        }
    }

    CHECK(fixture_create_file(target) == 0);
    CHECK(fixture_symlink("actual", link) == 0);
    transfer = import_destination(
        link,
        1U,
        REX_WIRE_TRANSFER_OVERWRITE_REPLACE,
        REX_WIRE_TRANSFER_MODE_AUTO,
        REX_WIRE_ROOT_KIND_DIRECTORY
    );
    check_import_error(transfer, "transfer_destination_unsupported");
    rex_transfer_free(transfer);
    transfer = import_destination(
        link,
        1U,
        REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY,
        REX_WIRE_ROOT_KIND_FILE
    );
    check_import_error(transfer, "transfer_destination_unsupported");
    rex_transfer_free(transfer);
    CHECK(fixture_remove(link) == 0 && fixture_remove(target) == 0);
    CHECK(fixture_mkdir(target) == 0 && fixture_symlink("actual", link) == 0);
    transfer = import_destination(
        link,
        1U,
        REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_AUTO,
        REX_WIRE_ROOT_KIND_DIRECTORY
    );
    CHECK(!rex_transfer_failed(transfer));
    CHECK(transfer->work.import.dest_mode == REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY);
    CHECK(strcmp(transfer->root_plan[0], "source") == 0);
    rex_transfer_free(transfer);
    transfer = import_destination(
        link,
        2U,
        REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY,
        REX_WIRE_ROOT_KIND_FILE
    );
    check_import_error(transfer, "transfer_destination_unsupported");
    rex_transfer_free(transfer);
    CHECK(fixture_remove(link) == 0 && fixture_rmdir(target) == 0);
    CHECK(fixture_symlink("link", link) == 0);
    transfer = import_destination(
        link,
        1U,
        REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_AUTO,
        REX_WIRE_ROOT_KIND_FILE
    );
    check_import_error(transfer, "internal_error");
    rex_transfer_free(transfer);
    CHECK(fixture_remove(link) == 0);
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_import_does_not_traverse_inner_symlink(void)
{
    char directory[200];
    char root[256];
    char outside[256];
    char subdir[256];
    char link[256];
    char escaped[256];
    rex_transfer *transfer;
    rex_wire_RootStart start;
    rex_wire_EntryStart entry;

    if (!fixture_has_symlinks())
        return;
    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(root, sizeof(root), "%s/root", directory);
    snprintf(outside, sizeof(outside), "%s/outside", directory);
    snprintf(subdir, sizeof(subdir), "%s/outside/sub", directory);
    snprintf(link, sizeof(link), "%s/root/link", directory);
    snprintf(escaped, sizeof(escaped), "%s/outside/sub/file", directory);
    CHECK(fixture_mkdir(root) == 0 && fixture_mkdir(outside) == 0 && fixture_mkdir(subdir) == 0);
    CHECK(fixture_symlink("../outside", link) == 0);
    transfer = import_destination(
        root,
        1U,
        REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_EXACT,
        REX_WIRE_ROOT_KIND_DIRECTORY
    );
    CHECK(!rex_transfer_failed(transfer));
    memset(&start, 0, sizeof(start));
    start.name = rt_str(transfer->root_plan[0]);
    CHECK(rt_import_root_start(transfer, &start) == REX_OK);
    memset(&entry, 0, sizeof(entry));
    entry.rel_path = rt_str("link/sub/file");
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    entry.size = 3U;
    CHECK(rt_import_begin_entry(transfer, &entry) != REX_OK);
    check_import_error(transfer, "bad_request");
    CHECK(!fixture_exists(escaped));
    rex_transfer_free(transfer);
    CHECK(
        fixture_remove(link) == 0 && fixture_rmdir(subdir) == 0 && fixture_rmdir(outside) == 0
        && fixture_rmdir(root) == 0 && fixture_rmdir(directory) == 0
    );
}

static void test_import_entry_limit(void)
{
    char directory[200];
    char root[256];
    char first[300];
    rex_transfer *transfer;
    rex_wire_RootStart start;
    rex_wire_EntryStart entry;
    rex_wire_ErrorReply error;
    rex_arena arena;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(root, sizeof(root), "%s/source", directory);
    snprintf(first, sizeof(first), "%s/one", root);
    transfer = import_destination(
        directory,
        0U,
        REX_WIRE_TRANSFER_OVERWRITE_MERGE,
        REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY,
        REX_WIRE_ROOT_KIND_DIRECTORY
    );
    CHECK(!rex_transfer_failed(transfer));
    transfer->limits.max_entries = 1U;
    memset(&start, 0, sizeof(start));
    start.name = rt_str(transfer->root_plan[0]);
    CHECK(rt_import_root_start(transfer, &start) == REX_OK);
    memset(&entry, 0, sizeof(entry));
    entry.rel_path = rt_str("one");
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    CHECK(rt_import_begin_entry(transfer, &entry) == REX_OK);
    CHECK(rt_import_end_entry(transfer) == REX_OK);
    memset(&entry, 0, sizeof(entry));
    entry.rel_path = rt_str("two");
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    CHECK(rt_import_begin_entry(transfer, &entry) != REX_OK);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_limit_exceeded");
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(fixture_remove(first) == 0 && fixture_rmdir(root) == 0 && fixture_rmdir(directory) == 0);
}

static void test_resolve_destination_entry(void)
{
    char directory[200];
    char target[256];
    char parent[256];
    char link[256];
    char path[512];
    char resolved[512];
    char expected[512];

    if (!fixture_has_symlinks())
        return;
    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(parent, sizeof(parent), "%s/actual", directory);
    CHECK(fixture_mkdir(parent) == 0);
    snprintf(target, sizeof(target), "%s/actual/nested", directory);
    CHECK(fixture_mkdir(target) == 0);
    snprintf(link, sizeof(link), "%s/link", directory);
    CHECK(fixture_symlink("actual/nested", link) == 0);
    snprintf(path, sizeof(path), "%s/link/../missing", directory);
    snprintf(expected, sizeof(expected), "%s/missing", parent);
    CHECK(rex_fs_resolve_entry(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    snprintf(path, sizeof(path), "%s/link/missing/../leaf", directory);
    snprintf(expected, sizeof(expected), "%s/leaf", target);
    CHECK(rex_fs_resolve_entry(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    snprintf(path, sizeof(path), "%s/missing/../link/leaf", directory);
    CHECK(rex_fs_resolve_entry(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    CHECK(rex_fs_resolve_absolute(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    strcpy(resolved, path);
    CHECK(rex_fs_resolve_entry(resolved, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    CHECK(rex_fs_resolve_entry(link, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, link) == 0);
    CHECK(rex_fs_resolve_absolute("/", resolved, 2U, NULL) == REX_OK);
    CHECK(strcmp(resolved, "/") == 0);
    CHECK(rex_fs_resolve_absolute("/.", resolved, 3U, NULL) == REX_OK);
    CHECK(rex_fs_resolve_entry("/.", resolved, 3U, NULL) == REX_OK);
    CHECK(rex_fs_resolve_absolute("/a", resolved, 3U, NULL) == REX_OK);
    CHECK(strcmp(resolved, "/a") == 0);
    CHECK(rex_fs_resolve_entry("/a", resolved, 3U, NULL) == REX_OK);
    CHECK(strcmp(resolved, "/a") == 0);
    CHECK(rex_fs_resolve_entry("/a", resolved, 2U, NULL) != REX_OK);
    CHECK(
        fixture_remove(link) == 0 && fixture_rmdir(target) == 0 && fixture_rmdir(parent) == 0
        && fixture_rmdir(directory) == 0
    );
}

static int text_is(rex_str value, const char *text)
{
    return value.len == strlen(text) && memcmp(value.data, text, value.len) == 0;
}

static int text_path_is(rex_str value, const char *text)
{
    char buffer[1024];

    if (value.len >= sizeof(buffer))
        return 0;
    memcpy(buffer, value.data, value.len);
    buffer[value.len] = '\0';
    return fixture_paths_equal(buffer, text);
}

static int bytes_contain(rex_extensions value, const char *text)
{
    rex_size index, length = strlen(text);
    for (index = 0U; index + length <= value.len; ++index)
        if (memcmp(value.data + index, text, length) == 0)
            return 1;
    return 0;
}

static void
decode_error(rex_transfer *transfer, rex_wire_ErrorReply *error, rex_arena *arena, const char *code)
{
    rex_view body;
    CHECK(rex_transfer_failed(transfer));
    CHECK(transfer->pending_kind == REX_MSG_ERROR);
    body.data = transfer->pending_body.data;
    body.len = transfer->pending_body.len;
    memset(error, 0, sizeof(*error));
    CHECK(rex_wire_ErrorReply_decode(body, error, arena, transfer->protocol_minor, NULL) == REX_OK);
    if (!text_is(error->code, code))
        fprintf(stderr, "expected %s, got %.*s\n", code, (int)error->code.len, error->code.data);
    CHECK(text_is(error->code, code));
}

static void
check_partial(const rex_wire_ErrorReply *error, rex_wire_DestinationState state, rex_size committed)
{
    const rex_wire_TransferComplete *partial;
    CHECK(error->has_transfer_result);
    CHECK(error->transfer_result.outcome.kind == REX_WIRE_TRANSFER_OUTCOME_KIND_SNAPSHOT);
    partial = &error->transfer_result.outcome.value.as_snapshot;
    CHECK(partial->destination_state == state);
    CHECK(partial->committed_roots.count == committed);
    check_snapshot(partial);
}

static rex_transfer *open_import(
    test_io *state,
    const char *destination,
    rex_wire_TransferOverwrite overwrite,
    unsigned roots,
    rex_wire_RootKind kind
)
{
    rex_transfer *transfer = NULL;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ImportOpen open;
    rex_wire_Root items[2];
    unsigned index;
    memset(&io, 0, sizeof(io));
    io.ctx = state;
    io.send = send_frame;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = 4095U;
    limits.max_entries = 64U;
    limits.max_archive_bytes = limits.max_entry_bytes = 1024U * 1024U;
    limits.max_envelope_bytes = 1024U * 1024U;
    memset(&open, 0, sizeof(open));
    memset(items, 0, sizeof(items));
    CHECK(roots == 1U || roots == 2U);
    for (index = 0U; index < roots; ++index) {
        items[index].name = rt_str(index == 0U ? "first" : "second");
        items[index].kind = kind;
    }
    open.transfer_id = rt_str("failure-test");
    open.destination = rt_str(destination);
    open.mode = roots == 1U ? REX_WIRE_TRANSFER_MODE_EXACT : REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY;
    open.overwrite = overwrite;
    open.create_parent = REX_TRUE;
    open.roots.items = items;
    open.roots.count = roots;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(
        rex_transfer_import_open(&transfer, &io, 1U, 0U, "daemon", "instance", &open, &limits, NULL)
        == REX_OK
    );
    CHECK(transfer != NULL && !rex_transfer_failed(transfer));
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(0U)), NULL) == REX_OK);
    CHECK(state->kind == REX_MSG_TRANSFER_ACCEPT);
    return transfer;
}

static rex_transfer *open_import_with_parent(
    test_io *state,
    const char *destination,
    rex_wire_TransferMode mode,
    int create_parent
)
{
    rex_transfer *transfer = NULL;
    rex_transfer_io io;
    rex_transfer_limits limits;
    rex_wire_ImportOpen open;
    rex_wire_Root root;

    memset(&io, 0, sizeof(io));
    io.ctx = state;
    io.send = send_frame;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = 4095U;
    limits.max_entries = 64U;
    limits.max_archive_bytes = limits.max_entry_bytes = 1024U * 1024U;
    limits.max_envelope_bytes = 1024U * 1024U;
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = rt_str("source");
    root.kind = REX_WIRE_ROOT_KIND_FILE;
    open.transfer_id = rt_str("path-test");
    open.destination = rt_str(destination);
    open.mode = mode;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_MERGE;
    open.create_parent = create_parent ? REX_TRUE : REX_FALSE;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    CHECK(
        rex_transfer_import_open(&transfer, &io, 1U, 0U, "daemon", "instance", &open, &limits, NULL)
        == REX_OK
    );
    CHECK(transfer != NULL);
    return transfer;
}

static void test_destination_path_normalization(void)
{
    char directory[200];
    char destination[300];
    char trailing[301];
    char deep[320];
    char expected[400];
    rex_transfer *transfer;
    rex_wire_RootStart start;
    rex_wire_ErrorReply error;
    rex_arena arena;
    test_io io;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    memset(&io, 0, sizeof(io));
    snprintf(destination, sizeof(destination), "%s/into", directory);
    snprintf(expected, sizeof(expected), "%s%csource", destination, fixture_separator());

    transfer = open_import_with_parent(&io, destination, REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY, 0);
    CHECK(!rex_transfer_failed(transfer));
    CHECK(transfer->work.import.dest_mode == REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY);
    CHECK(strcmp(transfer->root_plan[0], "source") == 0);
    CHECK(fixture_paths_equal(transfer->roots[0].local_path, expected));
    rex_transfer_free(transfer);

    snprintf(trailing, sizeof(trailing), "%s/", destination);
    transfer = open_import_with_parent(&io, trailing, REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY, 0);
    CHECK(!rex_transfer_failed(transfer));
    CHECK(fixture_paths_equal(transfer->roots[0].local_path, expected));
    rex_transfer_free(transfer);

    snprintf(deep, sizeof(deep), "%s/missing/into", directory);
    transfer = open_import_with_parent(&io, deep, REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY, 0);
    CHECK(rex_transfer_failed(transfer));
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_parent_missing");
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);

    transfer = open_import_with_parent(&io, deep, REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY, 1);
    CHECK(!rex_transfer_failed(transfer));
    memset(&start, 0, sizeof(start));
    start.root_index = 0U;
    start.name = rt_str(transfer->root_plan[0]);
    CHECK(rt_import_root_start(transfer, &start) == REX_OK);
    CHECK(!rex_transfer_failed(transfer));
    CHECK(fixture_exists(deep));
    rex_transfer_free(transfer);
    CHECK(fixture_rmdir(deep) == 0);
    snprintf(deep, sizeof(deep), "%s/missing", directory);
    CHECK(fixture_rmdir(deep) == 0);
    CHECK(fixture_rmdir(directory) == 0);
}

static void process_body(rex_transfer *transfer, rex_message_kind kind, const rex_buf *body)
{
    rex_buf input;
    rex_view view;
    view.data = body->data;
    view.len = body->len;
    rex_buf_init(&input);
    CHECK(rex_envelope_encode(&input, kind, view, NULL) == REX_OK);
    CHECK(
        rex_transfer_process(transfer, &input, 4U, rex_time_from_ms((rex_u64)(1U)), NULL) == REX_OK
    );
    rex_buf_free(&input);
}

static void accept_export_source(rex_transfer *transfer)
{
    rex_wire_TransferAccept accept;
    rex_str root_plan[1];
    rex_buf body;

    memset(&accept, 0, sizeof(accept));
    root_plan[0] = rt_str(transfer->roots[0].name_utf8);
    accept.destination_mode = REX_WIRE_TRANSFER_MODE_EXACT;
    accept.resolved_destination = rt_str("destination");
    accept.root_plan.items = root_plan;
    accept.root_plan.count = 1U;
    accept.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    rex_buf_init(&body);
    CHECK(rex_wire_TransferAccept_write(&body, &accept, 0U, NULL) == REX_OK);
    process_body(transfer, REX_MSG_TRANSFER_ACCEPT, &body);
    CHECK(transfer->phase == RT_PHASE_STREAM);
    rex_buf_free(&body);
}

static void start_root(rex_transfer *transfer, unsigned index)
{
    rex_wire_RootStart start;
    rex_buf body;
    memset(&start, 0, sizeof(start));
    start.root_index = index;
    start.name = rt_str(transfer->root_plan[index]);
    rex_buf_init(&body);
    CHECK(rex_wire_RootStart_write(&body, &start, 0U, NULL) == REX_OK);
    process_body(transfer, REX_MSG_ROOT_START, &body);
    rex_buf_free(&body);
}

static void start_file(rex_transfer *transfer, unsigned root, rex_u64 size)
{
    rex_wire_EntryStart entry;
    rex_buf body;
    memset(&entry, 0, sizeof(entry));
    entry.root_index = root;
    entry.rel_path = rt_str("");
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    entry.size = size;
    rex_buf_init(&body);
    CHECK(rex_wire_EntryStart_write(&body, &entry, 0U, NULL) == REX_OK);
    process_body(transfer, REX_MSG_ENTRY_START, &body);
    rex_buf_free(&body);
}

static void file_data(rex_transfer *transfer, const char *data)
{
    rex_buf body;
    rex_buf_init(&body);
    CHECK(rex_buf_append(&body, data, strlen(data), NULL) == REX_OK);
    process_body(transfer, REX_MSG_RAW_DATA, &body);
    rex_buf_free(&body);
}

static void end_file(rex_transfer *transfer)
{
    rex_wire_EntryEnd end;
    rex_buf body;
    memset(&end, 0, sizeof(end));
    rex_buf_init(&body);
    CHECK(rex_wire_EntryEnd_write(&body, &end, 0U, NULL) == REX_OK);
    process_body(transfer, REX_MSG_ENTRY_END, &body);
    rex_buf_free(&body);
}

static void test_conversion_error_classification(void)
{
    unsigned side, direction, oom;
    for (side = 0U; side < 2U; ++side) {
        for (direction = 0U; direction < 2U; ++direction) {
            for (oom = 0U; oom < 2U; ++oom) {
                rex_transfer transfer;
                rex_wire_ErrorReply error;
                rex_arena arena;
                char *out = NULL;
                rex_result result;

                if (oom && !fixture_allocation_injection())
                    continue;
                if (!oom && direction == 0U && !fixture_local_encoding_strict())
                    continue;
                memset(&transfer, 0, sizeof(transfer));
                transfer.side = side ? RT_SIDE_IMPORT : RT_SIDE_EXPORT;
                transfer.phase = RT_PHASE_STREAM;
                rex_buf_init(&transfer.pending_body);
                rex_arena_init(&arena);
                if (oom) {
                    fail_malloc_size = sizeof("conversion-probe");
                    fail_malloc_count = 1U;
                }
                result =
                    direction
                        ? rt_utf8_to_local(&transfer, oom ? "conversion-probe" : "\xff", &out, NULL)
                        : rt_local_to_utf8(
                              &transfer,
                              oom ? "conversion-probe" : "\xff",
                              &out,
                              NULL
                          );
                CHECK(result == (oom ? REX_ERR_NOMEM : REX_ERR_INVALID));
                CHECK(out == NULL && fail_malloc_count == 0U);
                decode_error(
                    &transfer,
                    &error,
                    &arena,
                    oom    ? "internal_error"
                    : side ? "transfer_destination_unsupported"
                           : "transfer_source_unsupported"
                );
                CHECK(text_is(error.kind, oom ? "internal" : "invalid_input"));
                if (oom)
                    CHECK(error.has_system && text_is(error.system.kind, "out_of_memory"));
                rex_arena_reset(&arena);
                rex_buf_free(&transfer.pending_body);
            }
        }
    }
}

static void test_decode_error_classification(void)
{
    unsigned peer, oom;
    for (peer = 0U; peer < 2U; ++peer) {
        for (oom = 0U; oom < 2U; ++oom) {
            rex_transfer transfer;
            rex_wire_ErrorReply error;
            rex_arena arena;
            rex_buf body;
            rex_u8 invalid = 0xffU;
            memset(&transfer, 0, sizeof(transfer));
            transfer.side = RT_SIDE_IMPORT;
            transfer.phase = RT_PHASE_STREAM;
            transfer.limits.max_envelope_bytes = 65536U;
            rex_buf_init(&transfer.pending_body);
            rex_buf_init(&body);
            rex_arena_init(&arena);
            CHECK(rex_buf_append(&body, &invalid, 1U, NULL) == REX_OK);
            fail_entry_decode = !peer && oom;
            fail_peer_decode = peer && oom;
            process_body(&transfer, peer ? REX_MSG_ERROR : REX_MSG_ENTRY_START, &body);
            fail_entry_decode = fail_peer_decode = 0;
            decode_error(&transfer, &error, &arena, oom ? "internal_error" : "bad_request");
            CHECK(text_is(error.kind, oom ? "internal" : "invalid_input"));
            rex_arena_reset(&arena);
            rex_buf_free(&body);
            rex_buf_free(&transfer.pending_body);
        }
    }
}

static rex_u32 ample_window(void *ctx, rex_u32 id)
{
    REX_UNUSED(ctx);
    REX_UNUSED(id);
    return 1024U * 1024U;
}

static void test_source_read_failures(void)
{
    char directory[200];
    char path[256];
    unsigned growth;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(path, sizeof(path), "%s/payload", directory);
    CHECK(fixture_write_file(path, "payload", 7U) == 0);
    for (growth = 0U; growth < 2U; ++growth) {
        rex_transfer transfer;
        test_io io;
        rex_wire_ErrorReply error;
        rex_arena arena;
        rex_fs_error fs_error;
        memset(&transfer, 0, sizeof(transfer));
        memset(&io, 0, sizeof(io));
        transfer.side = RT_SIDE_EXPORT;
        transfer.phase = RT_PHASE_STREAM;
        transfer.io.ctx = &io;
        transfer.io.send = send_frame;
        transfer.io.window = ample_window;
        transfer.limits.max_archive_bytes = 1024U;
        transfer.limits.max_entry_bytes = 7U;
        transfer.work.export.file_size = 7U;
        transfer.work.export.chunk = (char *)malloc(65536U);
        CHECK(transfer.work.export.chunk != NULL);
        transfer.path_buf = path;
        rex_buf_init(&transfer.pending_body);
        rex_arena_init(&arena);
        CHECK(rex_fs_open_read(path, &transfer.work.export.file, &fs_error) == REX_OK);
        read_calls = close_calls = 0U;
        fail_read_call = growth ? 0U : 1U;
        fail_growth_read = growth;
        CHECK(
            rex_transfer_flush(&transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), NULL) == REX_OK
        );
        fail_read_call = 0U;
        fail_growth_read = 0;
        CHECK(rex_transfer_failed(&transfer) && rex_transfer_finished(&transfer));
        CHECK(io.completions == 0U && io.kind == REX_MSG_ERROR);
        CHECK(read_calls == (growth ? 2U : 1U));
        CHECK(close_calls == 1U);
        CHECK(transfer.bytes == (growth ? 7U : 0U));
        decode_error(&transfer, &error, &arena, "internal_error");
        CHECK(error.has_system && error.system.has_os_code && error.system.os_code == EIO);
        CHECK(bytes_contain(error.details, "errno") && bytes_contain(error.details, "source_read"));
        rex_transfer_abort(&transfer);
        CHECK(close_calls == 1U);
        rex_arena_reset(&arena);
        rex_buf_free(&transfer.pending_body);
        free(transfer.work.export.chunk);
    }
    CHECK(fixture_remove(path) == 0);
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_source_directory_close_failure(void)
{
    char directory[200];
    unsigned cleanup;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    for (cleanup = 0U; cleanup < 2U; ++cleanup) {
        rex_transfer transfer;
        test_io io;
        rex_wire_ErrorReply error;
        rex_arena arena;
        rex_fs_error cause;
        char relative[1] = {0};
        int progress = 0;

        memset(&transfer, 0, sizeof(transfer));
        memset(&io, 0, sizeof(io));
        transfer.side = RT_SIDE_EXPORT;
        transfer.phase = RT_PHASE_STREAM;
        transfer.io.ctx = &io;
        transfer.io.send = send_frame;
        transfer.path_buf = directory;
        transfer.rel_buf = relative;
        transfer.work.export.depth = 1U;
        transfer.work.export.frames[0].path_len = strlen(directory);
        CHECK(rex_fs_opendir(directory, &transfer.work.export.frames[0].dir, &cause) == REX_OK);
        rex_buf_init(&transfer.pending_body);
        rex_arena_init(&arena);
        close_dir_calls = 0U;
        fail_close_dir = 1;
        if (cleanup) {
            fail_readdir = 1;
            fail_readdir_missing = 1;
            CHECK(rt_export_step(&transfer, &progress, NULL) == REX_ERR_IO);
            fail_readdir = 0;
            fail_readdir_missing = 0;
        } else {
            CHECK(rt_export_step(&transfer, &progress, NULL) == REX_ERR_IO);
        }
        fail_close_dir = 0;
        CHECK(close_dir_calls == 1U);
        CHECK(transfer.work.export.depth == 0U && transfer.work.export.frames[0].dir == NULL);
        decode_error(
            &transfer,
            &error,
            &arena,
            cleanup ? "transfer_source_missing" : "internal_error"
        );
        CHECK(error.has_system && error.system.has_os_code);
        CHECK(error.system.os_code == (cleanup ? ENOENT : EIO));
        CHECK(bytes_contain(error.details, cleanup ? "source_readdir" : "source_close_directory"));
        rex_transfer_abort(&transfer);
        CHECK(close_dir_calls == 1U && io.completions == 0U);
        rex_arena_reset(&arena);
        rex_buf_free(&transfer.pending_body);
    }
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_export_entry_limit(void)
{
    rex_transfer transfer;
    rex_wire_ErrorReply error;
    rex_arena arena;

    memset(&transfer, 0, sizeof(transfer));
    transfer.side = RT_SIDE_EXPORT;
    transfer.phase = RT_PHASE_STREAM;
    transfer.limits.max_entries = 1U;
    rex_buf_init(&transfer.pending_body);
    rex_arena_init(&arena);
    CHECK(
        rt_export_send_entry(&transfer, 0U, "one", REX_WIRE_ENTRY_KIND_FILE, 0U, 0, 0U, NULL)
        == REX_OK
    );
    CHECK(
        rt_export_send_entry(&transfer, 0U, "two", REX_WIRE_ENTRY_KIND_FILE, 0U, 0, 0U, NULL)
        != REX_OK
    );
    decode_error(&transfer, &error, &arena, "transfer_limit_exceeded");
    rex_arena_reset(&arena);
    rex_buf_free(&transfer.pending_body);
}

static void test_export_entry_size_change_warns(void)
{
    char directory[200];
    char path[256];
    rex_transfer transfer;
    test_io io;
    rex_fs_error fs_error;
    rex_u32 rounds = 0U;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(path, sizeof(path), "%s/payload", directory);
    CHECK(fixture_write_file(path, "payload", 7U) == 0);
    memset(&transfer, 0, sizeof(transfer));
    memset(&io, 0, sizeof(io));
    transfer.side = RT_SIDE_EXPORT;
    transfer.phase = RT_PHASE_STREAM;
    transfer.io.ctx = &io;
    transfer.io.send = send_frame;
    transfer.io.window = ample_window;
    transfer.limits.max_archive_bytes = 1024U;
    transfer.limits.max_entry_bytes = 1024U;
    transfer.limits.max_envelope_bytes = 65536U;
    transfer.work.export.file_size = 3U;
    transfer.work.export.chunk = (char *)malloc(65536U);
    CHECK(transfer.work.export.chunk != NULL);
    transfer.path_buf = path;
    rex_buf_init(&transfer.pending_body);
    CHECK(rex_fs_open_read(path, &transfer.work.export.file, &fs_error) == REX_OK);
    while (!rex_transfer_finished(&transfer) && rounds < 32U) {
        CHECK(
            rex_transfer_flush(&transfer, 65536U, rex_time_from_ms((rex_u64)(rounds + 1U)), NULL)
            == REX_OK
        );
        ++rounds;
    }
    CHECK(rex_transfer_finished(&transfer) && !rex_transfer_failed(&transfer));
    CHECK(transfer.bytes == 7U && transfer.work.export.file_sent == 7U);
    CHECK(transfer.warning_count == 1U);
    CHECK(strcmp(transfer.warnings[0].code, "transfer_source_size_changed") == 0);
    CHECK(transfer.warnings[0].message[0] != '\0');
    rex_transfer_abort(&transfer);
    rex_buf_free(&transfer.pending_body);
    free(transfer.work.export.chunk);
    CHECK(fixture_remove(path) == 0);
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_close_failure_backpressure(void)
{
    char directory[200];
    char path[256];
    rex_transfer *transfer;
    test_io io;
    rex_wire_ErrorReply error;
    rex_arena arena;
    unsigned index;
    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(path, sizeof(path), "%s/file", directory);
    memset(&io, 0, sizeof(io));
    transfer =
        open_import(&io, path, REX_WIRE_TRANSFER_OVERWRITE_FAIL, 1U, REX_WIRE_ROOT_KIND_FILE);
    start_root(transfer, 0U);
    start_file(transfer, 0U, 3U);
    file_data(transfer, "new");
    CHECK(!rex_transfer_failed(transfer));
    close_calls = 0U;
    fail_close = 1;
    io.blocked = 1;
    end_file(transfer);
    fail_close = 0;
    CHECK(close_calls == 1U);
    CHECK(transfer->work.import.file == NULL);
    CHECK(!transfer->roots[0].side.import.committed);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "internal_error");
    CHECK(error.has_system && error.system.os_code == EIO);
    check_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
    for (index = 0U; index < 4U; ++index) {
        CHECK(
            rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(index + 2U)), NULL)
            == REX_OK
        );
        CHECK(!rex_transfer_finished(transfer) && close_calls == 1U);
    }
    io.blocked = 0;
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(7U)), NULL) == REX_OK);
    CHECK(rex_transfer_finished(transfer) && io.kind == REX_MSG_ERROR && io.completions == 0U);
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(close_calls == 1U);
    CHECK(fixture_remove(path) == 0 && fixture_rmdir(directory) == 0);
}

static void test_parent_creation_failure(void)
{
    char directory[200];
    char first[256], second[256], path[256];
    rex_transfer *transfer;
    test_io io;
    rex_wire_ErrorReply error;
    rex_arena arena;
    unsigned changed;
    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(first, sizeof(first), "%s/one", directory);
    snprintf(second, sizeof(second), "%s/one/two", directory);
    snprintf(path, sizeof(path), "%s/one/two/file", directory);
    for (changed = 0U; changed < 2U; ++changed) {
        memset(&io, 0, sizeof(io));
        transfer =
            open_import(&io, path, REX_WIRE_TRANSFER_OVERWRITE_FAIL, 1U, REX_WIRE_ROOT_KIND_FILE);
        mkdir_calls = 0U;
        fail_mkdir_path = changed ? NULL : first;
        start_root(transfer, 0U);
        if (changed) {
            CHECK(!rex_transfer_failed(transfer));
            CHECK(fixture_exists(first) && fixture_exists(second));
            fail_open_path = path;
            start_file(transfer, 0U, 0U);
            fail_open_path = NULL;
        }
        fail_mkdir_path = NULL;
        rex_arena_init(&arena);
        decode_error(transfer, &error, &arena, "internal_error");
        check_partial(
            &error,
            changed ? REX_WIRE_DESTINATION_STATE_PARTIAL : REX_WIRE_DESTINATION_STATE_UNCHANGED,
            0U
        );
        CHECK(error.has_system && error.system.os_code == EIO);
        CHECK(mkdir_calls == (changed ? 2U : 1U));
        CHECK(!fixture_exists(path));
        if (!changed)
            CHECK(!fixture_exists(first) && !fixture_exists(second));
        rex_arena_reset(&arena);
        rex_transfer_free(transfer);
    }
    CHECK(fixture_rmdir(second) == 0 && fixture_rmdir(first) == 0 && fixture_rmdir(directory) == 0);
}

static void test_replace_partial_removal(void)
{
    char directory[200];
    char root[256], a[256], b[256];
    rex_transfer *transfer;
    test_io io;
    rex_wire_ErrorReply error;
    rex_arena arena;
    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(root, sizeof(root), "%s/root", directory);
    snprintf(a, sizeof(a), "%s/root/a", directory);
    snprintf(b, sizeof(b), "%s/root/b", directory);
    CHECK(fixture_mkdir(root) == 0);
    CHECK(fixture_create_file(a) == 0);
    CHECK(fixture_create_file(b) == 0);
    memset(&io, 0, sizeof(io));
    transfer = open_import(
        &io,
        root,
        REX_WIRE_TRANSFER_OVERWRITE_REPLACE,
        1U,
        REX_WIRE_ROOT_KIND_DIRECTORY
    );
    unlink_calls = 0U;
    fail_unlink_call = 2U;
    start_root(transfer, 0U);
    fail_unlink_call = 0U;
    CHECK(unlink_calls == 2U);
    CHECK((fixture_exists(a)) != (fixture_exists(b)));
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "internal_error");
    check_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
    CHECK(error.has_system && error.system.os_code == EIO);
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    if (fixture_exists(a))
        CHECK(fixture_remove(a) == 0);
    if (fixture_exists(b))
        CHECK(fixture_remove(b) == 0);
    CHECK(fixture_rmdir(root) == 0 && fixture_rmdir(directory) == 0);
}

static void test_replace_directory_removal_failure(void)
{
    char directory[200];
    char root[256];
    char child[280];
    rex_transfer *transfer;
    test_io io;
    rex_wire_ErrorReply error;
    rex_arena arena;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(root, sizeof(root), "%s/root", directory);
    snprintf(child, sizeof(child), "%s/child", root);
    CHECK(fixture_mkdir(root) == 0);
    CHECK(fixture_create_file(child) == 0);
    memset(&io, 0, sizeof(io));
    transfer = open_import(
        &io,
        root,
        REX_WIRE_TRANSFER_OVERWRITE_REPLACE,
        1U,
        REX_WIRE_ROOT_KIND_DIRECTORY
    );
    fail_rmdir_path = root;
    start_root(transfer, 0U);
    fail_rmdir_path = NULL;
    CHECK(fixture_exists(root) && !fixture_exists(child));
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "internal_error");
    CHECK(error.has_system && error.system.os_code == EIO);
    CHECK(bytes_contain(error.details, "destination_remove"));
    check_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(fixture_rmdir(root) == 0 && fixture_rmdir(directory) == 0);
}

static void test_destination_directory_close_failure(void)
{
    char directory[200], root[256], child[280];
    unsigned changed;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(root, sizeof(root), "%s/root", directory);
    snprintf(child, sizeof(child), "%s/child", root);
    for (changed = 0U; changed < 2U; ++changed) {
        rex_transfer *transfer;
        test_io io;
        rex_wire_ErrorReply error;
        rex_arena arena;

        CHECK(fixture_mkdir(root) == 0);
        if (changed)
            CHECK(fixture_create_file(child) == 0);
        memset(&io, 0, sizeof(io));
        transfer = open_import(
            &io,
            root,
            REX_WIRE_TRANSFER_OVERWRITE_REPLACE,
            1U,
            REX_WIRE_ROOT_KIND_DIRECTORY
        );
        close_dir_calls = 0U;
        fail_close_dir = 1;
        start_root(transfer, 0U);
        fail_close_dir = 0;
        CHECK(close_dir_calls == 1U && fixture_exists(root));
        CHECK(!fixture_exists(child));
        rex_arena_init(&arena);
        decode_error(transfer, &error, &arena, "internal_error");
        CHECK(error.has_system && error.system.os_code == EIO);
        CHECK(bytes_contain(error.details, "destination_remove"));
        check_partial(
            &error,
            changed ? REX_WIRE_DESTINATION_STATE_PARTIAL : REX_WIRE_DESTINATION_STATE_UNCHANGED,
            0U
        );
        CHECK(io.completions == 0U);
        rex_arena_reset(&arena);
        rex_transfer_free(transfer);
        CHECK(close_dir_calls == 1U);
        CHECK(fixture_rmdir(root) == 0);
    }
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_committed_and_warnings_without_allocations(void)
{
    unsigned replace;
    for (replace = 0U; replace < 2U; ++replace) {
        char directory[200];
        char first[256], second[256];
        test_io io;
        rex_transfer *transfer;
        rex_wire_ErrorReply error;
        const rex_wire_TransferComplete *partial;
        rex_wire_TransferWarning *warnings;
        rex_str *committed;
        rex_arena arena;
        unsigned index;
        CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
        snprintf(first, sizeof(first), "%s/first", directory);
        snprintf(second, sizeof(second), "%s/second", directory);
        memset(&io, 0, sizeof(io));
        transfer = open_import(
            &io,
            directory,
            replace ? REX_WIRE_TRANSFER_OVERWRITE_REPLACE : REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            2U,
            REX_WIRE_ROOT_KIND_FILE
        );
        start_root(transfer, 0U);
        start_file(transfer, 0U, 4U);
        file_data(transfer, "kept");
        end_file(transfer);
        CHECK(!rex_transfer_failed(transfer));
        start_root(transfer, 1U);
        CHECK(!rex_transfer_failed(transfer));
        CHECK(transfer->roots[0].side.import.committed);
        CHECK(!transfer->roots[1].side.import.committed);
        CHECK(fixture_paths_equal(transfer->roots[0].side.import.path_utf8, first));
        forbidden_allocations = 0U;
        forbid_allocations = 1;
        for (index = 0U; index < RT_MAX_WARNINGS + 3U; ++index)
            rt_warn(transfer, "test_mode_warning", "Mode could not be restored.");
        /* The second root receives invalid data without EntryStart. Even
           this error's snapshot must preserve earlier facts without malloc. */
        file_data(transfer, "invalid");
        forbid_allocations = 0;
        CHECK(forbidden_allocations == 0U);
        rex_arena_init(&arena);
        decode_error(transfer, &error, &arena, "bad_request");
        check_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 1U);
        partial = &error.transfer_result.outcome.value.as_snapshot;
        committed = (rex_str *)partial->committed_roots.items;
        CHECK(text_path_is(committed[0], first));
        CHECK(partial->warnings.count == RT_MAX_WARNINGS + 1U);
        warnings = (rex_wire_TransferWarning *)partial->warnings.items;
        for (index = 0U; index < RT_MAX_WARNINGS; ++index) {
            CHECK(text_is(warnings[index].code, "test_mode_warning"));
            CHECK(text_is(warnings[index].message, "Mode could not be restored."));
        }
        CHECK(text_is(warnings[RT_MAX_WARNINGS].code, "transfer_warnings_omitted"));
        CHECK(
            text_is(warnings[RT_MAX_WARNINGS].message, "Omitted 3 additional transfer warnings.")
        );
        CHECK(fixture_exists(first) && !fixture_exists(second));
        rex_arena_reset(&arena);
        rex_transfer_free(transfer);
        CHECK(fixture_remove(first) == 0 && fixture_rmdir(directory) == 0);
    }
}

static void test_completion_snapshot_without_allocations(void)
{
    char directory[200];
    char path[256];
    test_io io;
    rex_transfer *transfer;
    rex_wire_TransferComplete complete;
    rex_wire_TransferWarning *warnings;
    rex_arena arena;
    rex_view body;
    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(path, sizeof(path), "%s/file", directory);
    memset(&io, 0, sizeof(io));
    transfer =
        open_import(&io, path, REX_WIRE_TRANSFER_OVERWRITE_FAIL, 1U, REX_WIRE_ROOT_KIND_FILE);
    start_root(transfer, 0U);
    start_file(transfer, 0U, 0U);
    end_file(transfer);
    forbidden_allocations = 0U;
    forbid_allocations = 1;
    rt_warn(transfer, "test_mode_warning", "Mode could not be restored.");
    CHECK(rt_import_finish(transfer) == REX_OK);
    forbid_allocations = 0;
    CHECK(forbidden_allocations == 0U);
    CHECK(!rex_transfer_failed(transfer) && transfer->pending_kind == REX_MSG_TRANSFER_COMPLETE);
    rex_arena_init(&arena);
    body.data = transfer->pending_body.data;
    body.len = transfer->pending_body.len;
    CHECK(rex_wire_TransferComplete_decode(body, &complete, &arena, 0U, NULL) == REX_OK);
    CHECK(complete.committed_roots.count == 1U);
    CHECK(text_path_is(((rex_str *)complete.committed_roots.items)[0], path));
    CHECK(complete.warnings.count == 1U);
    warnings = (rex_wire_TransferWarning *)complete.warnings.items;
    CHECK(text_is(warnings[0].code, "test_mode_warning"));
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(2U)), NULL) == REX_OK);
    CHECK(io.completions == 1U && rex_transfer_finished(transfer));
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(fixture_remove(path) == 0 && fixture_rmdir(directory) == 0);
}

static void test_peer_error_preserved_during_cleanup(void)
{
    char directory[200];
    char path[256];
    test_io io;
    rex_transfer *transfer;
    rex_wire_ErrorReply peer_error, error;
    rex_wire_TransferWarning *warnings;
    rex_arena arena;
    rex_buf body;
    static rex_u8 details[] = {1U, 1U, 'x', 5U, 3U, 'y', 'e', 's'};
    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(path, sizeof(path), "%s/file", directory);
    memset(&io, 0, sizeof(io));
    transfer =
        open_import(&io, path, REX_WIRE_TRANSFER_OVERWRITE_FAIL, 1U, REX_WIRE_ROOT_KIND_FILE);
    start_root(transfer, 0U);
    start_file(transfer, 0U, 100U);
    file_data(transfer, "prefix");
    CHECK(rt_import_record_dir_mode(transfer, directory, 1, 0700U) == REX_OK);
    memset(&peer_error, 0, sizeof(peer_error));
    peer_error.kind = rt_str("future_source_kind");
    peer_error.code = rt_str("future_source_error");
    peer_error.message = rt_str("original source failure");
    peer_error.retryable = REX_TRUE;
    peer_error.has_retry_after_ms = REX_TRUE;
    peer_error.retry_after_ms = 77U;
    peer_error.has_operation = REX_TRUE;
    peer_error.operation = rt_str("source-read");
    peer_error.has_target = REX_TRUE;
    peer_error.target = rt_str("original-target");
    peer_error.has_system = REX_TRUE;
    peer_error.system.kind = rt_str("future_system_kind");
    peer_error.system.has_os_code = REX_TRUE;
    peer_error.system.os_code = 123;
    peer_error.system.has_endpoint = REX_TRUE;
    peer_error.system.endpoint = rt_str("source-endpoint");
    peer_error.details.data = details;
    peer_error.details.len = sizeof(details);
    rex_buf_init(&body);
    CHECK(rex_wire_ErrorReply_write(&body, &peer_error, 0U, NULL) == REX_OK);
    close_calls = 0U;
    fail_close = fail_chmod = 1;
    io.blocked = 1;
    process_body(transfer, REX_MSG_ERROR, &body);
    fail_close = fail_chmod = 0;
    CHECK(close_calls == 1U);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "future_source_error");
    CHECK(text_is(error.kind, "future_source_kind"));
    CHECK(text_is(error.message, "original source failure"));
    CHECK(error.retryable && error.has_retry_after_ms && error.retry_after_ms == 77U);
    CHECK(error.has_target && text_is(error.target, "original-target"));
    CHECK(error.has_operation && text_is(error.operation, "source-read"));
    CHECK(error.has_system && text_is(error.system.kind, "future_system_kind"));
    CHECK(error.system.has_os_code && error.system.os_code == 123);
    CHECK(error.system.has_endpoint && text_is(error.system.endpoint, "source-endpoint"));
    CHECK(
        error.details.len == sizeof(details)
        && memcmp(error.details.data, details, sizeof(details)) == 0
    );
    check_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
    CHECK(error.transfer_result.outcome.value.as_snapshot.warnings.count == 2U);
    warnings =
        (rex_wire_TransferWarning *)error.transfer_result.outcome.value.as_snapshot.warnings.items;
    CHECK(text_is(warnings[0].code, "transfer_directory_mode_cleanup_failed"));
    CHECK(text_is(warnings[1].code, "transfer_cleanup_failed"));
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), NULL) == REX_OK);
    CHECK(close_calls == 1U && !rex_transfer_finished(transfer));
    io.blocked = 0;
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(2U)), NULL) == REX_OK);
    CHECK(rex_transfer_finished(transfer) && io.kind == REX_MSG_ERROR && io.completions == 0U);
    rex_arena_reset(&arena);
    rex_buf_free(&body);
    rex_transfer_free(transfer);
    CHECK(close_calls == 1U);
    CHECK(fixture_remove(path) == 0 && fixture_rmdir(directory) == 0);
}

static void test_import_terminal_encoding_fallback(void)
{
    unsigned mode;
    for (mode = 0U; mode < 3U; ++mode) {
        char directory[200];
        char path[256];
        test_io io;
        rex_transfer *transfer;
        rex_wire_ErrorReply error;
        rex_arena arena;
        rex_error cause;
        rex_wire_ErrorReply peer_error;
        rex_buf body, input;
        rex_view peer_body;
        unsigned encodes;
        CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
        snprintf(path, sizeof(path), "%s/file", directory);
        memset(&io, 0, sizeof(io));
        transfer =
            open_import(&io, path, REX_WIRE_TRANSFER_OVERWRITE_FAIL, 1U, REX_WIRE_ROOT_KIND_FILE);
        start_root(transfer, 0U);
        start_file(transfer, 0U, 0U);
        close_calls = 0U;
        end_file(transfer);
        CHECK(close_calls == 1U);
        rex_buf_init(&body);
        rex_buf_init(&input);
        if (mode == 1U) {
            memset(&peer_error, 0, sizeof(peer_error));
            peer_error.kind = rt_str("internal");
            peer_error.code = rt_str("internal_error");
            peer_error.message = rt_str("source failed");
            CHECK(rex_wire_ErrorReply_write(&body, &peer_error, 0U, NULL) == REX_OK);
            peer_body.data = body.data;
            peer_body.len = body.len;
            CHECK(rex_envelope_encode(&input, REX_MSG_ERROR, peer_body, NULL) == REX_OK);
        }
        encodes = error_encodes;
        fail_error_encoding = mode == 1U ? 1 : mode == 0U ? 2 : 0;
        fail_complete_encoding = mode == 2U;
        if (mode == 2U) {
            CHECK(rt_import_finish(transfer) == REX_OK);
        } else if (mode == 1U) {
            /* Two failed terminal encodes must cross the public boundary
               immediately so the owner can reset this stream. */
            CHECK(
                rex_transfer_process(transfer, &input, 4U, rex_time_from_ms((rex_u64)(1U)), &cause)
                == REX_ERR_NOMEM
            );
        } else {
            CHECK(
                rt_destination_failure(transfer, "invalid_input", "bad_request", "terminal failure")
                != REX_OK
            );
        }
        fail_error_encoding = fail_complete_encoding = 0;
        CHECK(rex_transfer_failed(transfer));
        CHECK(io.completions == 0U && close_calls == 1U);
        if (mode == 1U) {
            CHECK(error_encodes == encodes + 2U);
            CHECK(
                rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), &cause)
                == REX_ERR_NOMEM
            );
            CHECK(cause.code == REX_ERR_NOMEM && !rex_transfer_finished(transfer));
            CHECK(
                rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(2U)), &cause)
                == REX_ERR_NOMEM
            );
            CHECK(io.sent == 1U); /* Only the earlier Accept was sent. */
        } else {
            rex_arena_init(&arena);
            decode_error(transfer, &error, &arena, mode == 2U ? "internal_error" : "bad_request");
            CHECK(error.has_transfer_result);
            CHECK(
                error.transfer_result.outcome.kind
                == (mode == 0U ? REX_WIRE_TRANSFER_OUTCOME_KIND_UNCONFIRMED
                               : REX_WIRE_TRANSFER_OUTCOME_KIND_SNAPSHOT)
            );
            io.blocked = 1;
            CHECK(
                rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), NULL)
                == REX_OK
            );
            CHECK(!rex_transfer_finished(transfer));
            io.blocked = 0;
            CHECK(
                rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(2U)), NULL)
                == REX_OK
            );
            CHECK(rex_transfer_finished(transfer) && io.kind == REX_MSG_ERROR);
            rex_arena_reset(&arena);
        }
        rex_buf_free(&input);
        rex_buf_free(&body);
        rex_transfer_free(transfer);
        CHECK(close_calls == 1U);
        CHECK(fixture_remove(path) == 0 && fixture_rmdir(directory) == 0);
    }
}

static void test_root_and_terminal_input_order(void)
{
    unsigned after_complete;
    for (after_complete = 0U; after_complete < 2U; ++after_complete) {
        char directory[200];
        char first[256], second[256], late[256];
        test_io io;
        rex_transfer *transfer;
        rex_wire_EntryStart entry;
        rex_wire_ErrorReply error;
        rex_arena arena;
        rex_buf body;
        CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
        snprintf(first, sizeof(first), "%s/first", directory);
        snprintf(second, sizeof(second), "%s/second", directory);
        snprintf(late, sizeof(late), "%s/late", directory);
        memset(&io, 0, sizeof(io));
        transfer = open_import(
            &io,
            directory,
            REX_WIRE_TRANSFER_OVERWRITE_MERGE,
            after_complete ? 1U : 2U,
            REX_WIRE_ROOT_KIND_DIRECTORY
        );
        start_root(transfer, 0U);
        memset(&entry, 0, sizeof(entry));
        entry.rel_path = rt_str("");
        entry.kind = REX_WIRE_ENTRY_KIND_DIRECTORY;
        rex_buf_init(&body);
        CHECK(rex_wire_EntryStart_write(&body, &entry, 0U, NULL) == REX_OK);
        process_body(transfer, REX_MSG_ENTRY_START, &body);
        CHECK(!rex_transfer_failed(transfer));
        if (!after_complete) {
            /* A directory has no open file handle, but still requires its
               EntryEnd before the next root may commit it. */
            start_root(transfer, 1U);
            CHECK(!transfer->roots[0].side.import.committed);
            CHECK(!transfer->roots[1].side.import.started);
            CHECK(!fixture_exists(second));
        } else {
            end_file(transfer);
            CHECK(rt_import_finish(transfer) == REX_OK);
            CHECK(transfer->pending_kind == REX_MSG_TRANSFER_COMPLETE);
            io.blocked = 1;
            CHECK(
                rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), NULL)
                == REX_OK
            );
            rex_buf_clear(&body);
            memset(&entry, 0, sizeof(entry));
            entry.rel_path = rt_str("late");
            entry.kind = REX_WIRE_ENTRY_KIND_FILE;
            CHECK(rex_wire_EntryStart_write(&body, &entry, 0U, NULL) == REX_OK);
            process_body(transfer, REX_MSG_ENTRY_START, &body);
            CHECK(!fixture_exists(late));
            CHECK(io.completions == 0U);
        }
        rex_arena_init(&arena);
        decode_error(transfer, &error, &arena, "bad_request");
        CHECK(rex_transfer_failed(transfer));
        CHECK(error.has_transfer_result);
        CHECK(error.transfer_result.outcome.kind == REX_WIRE_TRANSFER_OUTCOME_KIND_SNAPSHOT);
        CHECK(
            error.transfer_result.outcome.value.as_snapshot.committed_roots.count == after_complete
        );
        rex_arena_reset(&arena);
        rex_buf_free(&body);
        rex_transfer_free(transfer);
        if (!after_complete)
            CHECK(fixture_rmdir(first) == 0);
        CHECK(fixture_rmdir(directory) == 0);
    }
}

static void test_short_write_and_cleanup_error(void)
{
    char directory[200];
    char path[256], actual[8];
    test_io io;
    rex_transfer *transfer;
    rex_wire_ErrorReply error;
    rex_arena arena;
    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(path, sizeof(path), "%s/file", directory);
    memset(&io, 0, sizeof(io));
    transfer =
        open_import(&io, path, REX_WIRE_TRANSFER_OVERWRITE_FAIL, 1U, REX_WIRE_ROOT_KIND_FILE);
    start_root(transfer, 0U);
    start_file(transfer, 0U, 7U);
    injected_write_calls = close_calls = 0U;
    fail_after_write_prefix = fail_close = 1;
    file_data(transfer, "payload");
    fail_after_write_prefix = fail_close = 0;
    CHECK(injected_write_calls == 2U && close_calls == 1U);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "internal_error");
    CHECK(error.has_system && error.system.has_os_code && error.system.os_code == ENOSPC);
    CHECK(text_is(error.system.kind, "storage_full"));
    CHECK(bytes_contain(error.details, "errno"));
    check_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
    CHECK(error.transfer_result.outcome.value.as_snapshot.warnings.count == 1U);
    /* Partial byte counters may lag a short-write prefix; the destination
       state and primary ENOSPC must still describe the real modification. */
    {
        rex_size got = 0U;
        CHECK(fixture_read_file(path, actual, sizeof(actual), &got) == 0);
        CHECK(got == 1U && actual[0] == 'p');
    }
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(2U)), NULL) == REX_OK);
    CHECK(io.kind == REX_MSG_ERROR && io.completions == 0U);
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(close_calls == 1U);
    CHECK(fixture_remove(path) == 0 && fixture_rmdir(directory) == 0);
}

static void test_entry_size_is_an_initial_hint(void)
{
    char directory[200];
    char first[256], second[256];
    test_io io;
    rex_transfer *transfer;
    rex_wire_ErrorReply error;
    rex_arena arena;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(first, sizeof(first), "%s/first", directory);
    snprintf(second, sizeof(second), "%s/second", directory);

    memset(&io, 0, sizeof(io));
    transfer =
        open_import(&io, first, REX_WIRE_TRANSFER_OVERWRITE_FAIL, 1U, REX_WIRE_ROOT_KIND_FILE);
    start_root(transfer, 0U);
    start_file(transfer, 0U, 100U);
    file_data(transfer, "abc");
    end_file(transfer);
    CHECK(!rex_transfer_failed(transfer));
    CHECK(transfer->files == 1U && transfer->entries == 1U && transfer->bytes == 3U);
    CHECK(fixture_exists(first));
    rex_transfer_free(transfer);

    memset(&io, 0, sizeof(io));
    transfer =
        open_import(&io, second, REX_WIRE_TRANSFER_OVERWRITE_FAIL, 1U, REX_WIRE_ROOT_KIND_FILE);
    transfer->limits.max_entry_bytes = 2U;
    start_root(transfer, 0U);
    start_file(transfer, 0U, 1U);
    file_data(transfer, "abc");
    CHECK(rex_transfer_failed(transfer));
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_limit_exceeded");
    check_partial(&error, REX_WIRE_DESTINATION_STATE_PARTIAL, 0U);
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);

    CHECK(fixture_remove(first) == 0);
    CHECK(fixture_remove(second) == 0);
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_path_component_rules(void)
{
    char long_name[257];

    CHECK(rt_component_valid("a", 0));
    CHECK(rt_component_valid("a.b", 0));
#if defined(REX_PLATFORM_OS2)
    CHECK(!rt_component_valid("...", 0));
#else
    CHECK(rt_component_valid("...", 0));
#endif
    CHECK(!rt_component_valid("", 0));
    CHECK(!rt_component_valid(".", 0));
    CHECK(!rt_component_valid("..", 0));
    CHECK(!rt_component_valid("a/b", 0));
    memset(long_name, 'a', sizeof(long_name) - 1U);
    long_name[sizeof(long_name) - 1U] = '\0';
    CHECK(!rt_component_valid(long_name, 0));

#if defined(REX_PLATFORM_OS2)
    CHECK(!rt_component_valid("a\\b", 0));
    CHECK(!rt_component_valid("a:b", 0));
    CHECK(!rt_component_valid("name.", 0));
    CHECK(!rt_component_valid("name ", 0));
    CHECK(rt_reserved_name("CON"));
    CHECK(rt_reserved_name("con.txt"));
    CHECK(rt_reserved_name("LPT1"));
    CHECK(!rt_reserved_name("COM0"));
    CHECK(!rt_reserved_name("LPT10"));
    CHECK(!rt_reserved_name("plain"));
#endif
}

static rex_transfer *open_import_raw_with_limits(
    test_io *state,
    rex_wire_ImportOpen *open,
    rex_u64 max_path_bytes,
    rex_u64 max_envelope_bytes
)
{
    rex_transfer *transfer = NULL;
    rex_transfer_io io;
    rex_transfer_limits limits;

    memset(&io, 0, sizeof(io));
    io.ctx = state;
    io.send = send_frame;
    memset(&limits, 0, sizeof(limits));
    limits.max_path_bytes = max_path_bytes;
    limits.max_entries = 64U;
    limits.max_archive_bytes = limits.max_entry_bytes = 1024U * 1024U;
    limits.max_envelope_bytes = max_envelope_bytes;
    CHECK(
        rex_transfer_import_open(&transfer, &io, 1U, 0U, "daemon", "instance", open, &limits, NULL)
        == REX_OK
    );
    CHECK(transfer != NULL);
    return transfer;
}

static rex_transfer *
open_import_raw_with_limit(test_io *state, rex_wire_ImportOpen *open, rex_u64 max_path_bytes)
{
    return open_import_raw_with_limits(state, open, max_path_bytes, 1024U * 1024U);
}

static rex_transfer *open_import_raw(test_io *state, rex_wire_ImportOpen *open)
{
    return open_import_raw_with_limit(state, open, 4095U);
}

static void test_import_root_path_limit_boundary(void)
{
    char directory[200];
    rex_size max_path_bytes;
    test_io io;
    rex_wire_ImportOpen open;
    rex_wire_Root root;
    rex_wire_ErrorReply error;
    rex_arena arena;
    rex_transfer *transfer;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    memset(&io, 0, sizeof(io));
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = rt_str("root");
    root.kind = REX_WIRE_ROOT_KIND_FILE;
    open.transfer_id = rt_str("root-path-limit");
    open.destination = rt_str(directory);
    open.mode = REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_MERGE;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    max_path_bytes = strlen(directory) + 1U + root.name.len;

    transfer = open_import_raw_with_limit(&io, &open, max_path_bytes);
    CHECK(!rex_transfer_failed(transfer));
    CHECK(strlen(transfer->roots[0].local_path) == max_path_bytes);
    rex_transfer_free(transfer);

    transfer = open_import_raw_with_limit(&io, &open, max_path_bytes - 1U);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_limit_exceeded");
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_import_too_long_root_rejected(void)
{
    char directory[200];
    char root_name[256];
    rex_size max_path_bytes;
    test_io io;
    rex_wire_ImportOpen open;
    rex_wire_Root root;
    rex_wire_ErrorReply error;
    rex_arena arena;
    rex_transfer *transfer;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    max_path_bytes = strlen(directory);
    CHECK(max_path_bytes + 1U < sizeof(root_name));
    memset(root_name, 'r', (size_t)(max_path_bytes + 1U));
    root_name[max_path_bytes + 1U] = '\0';
    memset(&io, 0, sizeof(io));
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = rt_str(root_name);
    root.kind = REX_WIRE_ROOT_KIND_FILE;
    open.transfer_id = rt_str("long-root-name");
    open.destination = rt_str(directory);
    open.mode = REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_MERGE;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;

    transfer = open_import_raw_with_limit(&io, &open, max_path_bytes);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_destination_unsupported");
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_import_nested_path_limit_boundary(void)
{
    static const char relative[] = "branch/file";
    char directory[200];
    char branch[256];
    char path[320];
    rex_size max_path_bytes;
    test_io io;
    rex_wire_ImportOpen open;
    rex_wire_Root root;
    rex_wire_EntryStart entry;
    rex_wire_ErrorReply error;
    rex_arena arena;
    rex_buf body;
    rex_transfer *transfer;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(branch, sizeof(branch), "%s%cbranch", directory, fixture_separator());
    snprintf(path, sizeof(path), "%s%cfile", branch, fixture_separator());
    max_path_bytes = strlen(directory) + 1U + strlen(relative);
    memset(&io, 0, sizeof(io));
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = rt_str("source");
    root.kind = REX_WIRE_ROOT_KIND_FILE;
    open.transfer_id = rt_str("nested-path-limit");
    open.destination = rt_str(directory);
    open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_FAIL;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;

    transfer = open_import_raw_with_limit(&io, &open, max_path_bytes);
    start_root(transfer, 0U);
    memset(&entry, 0, sizeof(entry));
    entry.root_index = 0U;
    entry.rel_path = rt_str(relative);
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    rex_buf_init(&body);
    CHECK(rex_wire_EntryStart_write(&body, &entry, 0U, NULL) == REX_OK);
    process_body(transfer, REX_MSG_ENTRY_START, &body);
    CHECK(!rex_transfer_failed(transfer) && transfer->work.import.file != NULL);
    end_file(transfer);
    CHECK(!rex_transfer_failed(transfer) && fixture_exists(path));
    rex_buf_free(&body);
    rex_transfer_free(transfer);
    CHECK(fixture_remove(path) == 0);
    CHECK(fixture_rmdir(branch) == 0);

    memset(&io, 0, sizeof(io));
    transfer = open_import_raw_with_limit(&io, &open, max_path_bytes - 1U);
    start_root(transfer, 0U);
    rex_buf_init(&body);
    CHECK(rex_wire_EntryStart_write(&body, &entry, 0U, NULL) == REX_OK);
    process_body(transfer, REX_MSG_ENTRY_START, &body);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_limit_exceeded");
    CHECK(!fixture_exists(branch));
    rex_arena_reset(&arena);
    rex_buf_free(&body);
    rex_transfer_free(transfer);
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_export_path_limit_boundaries(void)
{
    char directory[200];
    char root_file[256];
    char branch[256];
    char nested_file[320];
    test_io io;
    rex_transfer *transfer;
    rex_wire_ErrorReply error;
    rex_arena arena;
    rex_size max_path_bytes;
    unsigned rounds;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(root_file, sizeof(root_file), "%s%croot", directory, fixture_separator());
    CHECK(fixture_create_file(root_file) == 0);

    memset(&io, 0, sizeof(io));
    max_path_bytes = strlen(root_file);
    transfer = open_export_source(&io, root_file, max_path_bytes);
    CHECK(!rex_transfer_failed(transfer));
    rex_transfer_free(transfer);

    memset(&io, 0, sizeof(io));
    transfer = open_export_source(&io, root_file, max_path_bytes - 1U);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_limit_exceeded");
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(fixture_remove(root_file) == 0);

    snprintf(branch, sizeof(branch), "%s%cbranch", directory, fixture_separator());
    CHECK(fixture_mkdir(branch) == 0);
    snprintf(nested_file, sizeof(nested_file), "%s%cfile", branch, fixture_separator());
    CHECK(fixture_create_file(nested_file) == 0);
    max_path_bytes = strlen(nested_file);

    memset(&io, 0, sizeof(io));
    transfer = open_export_source(&io, directory, max_path_bytes);
    accept_export_source(transfer);
    for (rounds = 0U; !rex_transfer_finished(transfer) && rounds < 16U; ++rounds)
        CHECK(
            rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(rounds + 1U)), NULL)
            == REX_OK
        );
    CHECK(rex_transfer_finished(transfer) && !rex_transfer_failed(transfer));
    rex_transfer_free(transfer);

    memset(&io, 0, sizeof(io));
    transfer = open_export_source(&io, directory, max_path_bytes - 1U);
    accept_export_source(transfer);
    CHECK(rex_transfer_flush(transfer, 65536U, rex_time_from_ms((rex_u64)(1U)), NULL) == REX_OK);
    CHECK(rex_transfer_failed(transfer));
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_limit_exceeded");
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(fixture_remove(nested_file) == 0);
    CHECK(fixture_rmdir(branch) == 0 && fixture_rmdir(directory) == 0);
}

static void test_export_plan_limit_boundary(void)
{
    char directory[200];
    char source[256];
    test_io io;
    rex_transfer *transfer;
    rex_wire_ErrorReply error;
    rex_arena arena;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(source, sizeof(source), "%s%csource", directory, fixture_separator());
    CHECK(fixture_create_file(source) == 0);
    memset(&io, 0, sizeof(io));
    transfer = open_export_with_plan_bytes(&io, source, RT_PLAN_BYTES);
    CHECK(!rex_transfer_failed(transfer));
    rex_transfer_free(transfer);

    memset(&io, 0, sizeof(io));
    transfer = open_export_with_plan_bytes(&io, source, RT_PLAN_BYTES + 1U);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_limit_exceeded");
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(fixture_remove(source) == 0 && fixture_rmdir(directory) == 0);
}

static void test_import_terminal_reserve_clamp(void)
{
    char directory[200];
    char destination[256];
    test_io io;
    rex_wire_ImportOpen open;
    rex_wire_Root root;
    rex_transfer *transfer;
    const rex_u64 envelope_limit = 512U;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(destination, sizeof(destination), "%s%cfile", directory, fixture_separator());
    memset(&io, 0, sizeof(io));
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = rt_str("file");
    root.kind = REX_WIRE_ROOT_KIND_FILE;
    open.transfer_id = rt_str("terminal-reserve");
    open.destination = rt_str(destination);
    open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_FAIL;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;

    transfer = open_import_raw_with_limits(&io, &open, 4095U, envelope_limit);
    CHECK(!rex_transfer_failed(transfer));
    CHECK(transfer->pending_body.cap == envelope_limit);
    rex_transfer_free(transfer);
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_import_envelope_limit_boundary(void)
{
    char directory[200];
    char destination[256];
    rex_u8 payload[512];
    test_io io;
    rex_wire_ImportOpen open;
    rex_wire_Root root;
    rex_wire_EntryStart entry;
    rex_wire_ErrorReply error;
    rex_arena arena;
    rex_buf raw_body;
    rex_buf frame;
    rex_buf input;
    rex_view body_view;
    rex_transfer *transfer;
    rex_u64 envelope_limit;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(destination, sizeof(destination), "%s%cfile", directory, fixture_separator());
    memset(payload, 'x', sizeof(payload));
    rex_buf_init(&raw_body);
    rex_buf_init(&frame);
    CHECK(rex_buf_append(&raw_body, payload, sizeof(payload), NULL) == REX_OK);
    body_view.data = raw_body.data;
    body_view.len = raw_body.len;
    CHECK(rex_envelope_encode(&frame, REX_MSG_RAW_DATA, body_view, NULL) == REX_OK);
    envelope_limit = raw_body.len + 1U;
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = rt_str("file");
    root.kind = REX_WIRE_ROOT_KIND_FILE;
    open.transfer_id = rt_str("envelope-limit");
    open.destination = rt_str(destination);
    open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_FAIL;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;
    memset(&entry, 0, sizeof(entry));
    entry.root_index = 0U;
    entry.rel_path = rt_str("");
    entry.kind = REX_WIRE_ENTRY_KIND_FILE;
    entry.size = sizeof(payload);

    memset(&io, 0, sizeof(io));
    transfer = open_import_raw(&io, &open);
    start_root(transfer, 0U);
    {
        rex_buf entry_body;
        rex_buf_init(&entry_body);
        CHECK(rex_wire_EntryStart_write(&entry_body, &entry, 0U, NULL) == REX_OK);
        process_body(transfer, REX_MSG_ENTRY_START, &entry_body);
        rex_buf_free(&entry_body);
    }
    transfer->limits.max_envelope_bytes = envelope_limit;
    rex_buf_init(&input);
    CHECK(rex_buf_append(&input, frame.data, frame.len, NULL) == REX_OK);
    CHECK(rex_transfer_process(transfer, &input, 4U, rex_time_from_ms(1U), NULL) == REX_OK);
    CHECK(input.len == 0U && !rex_transfer_failed(transfer));
    CHECK(transfer->bytes == sizeof(payload));
    CHECK(rt_import_end_entry(transfer) == REX_OK);
    rex_buf_free(&input);
    rex_transfer_free(transfer);
    CHECK(fixture_remove(destination) == 0);

    memset(&io, 0, sizeof(io));
    transfer = open_import_raw(&io, &open);
    start_root(transfer, 0U);
    {
        rex_buf entry_body;
        rex_buf_init(&entry_body);
        CHECK(rex_wire_EntryStart_write(&entry_body, &entry, 0U, NULL) == REX_OK);
        process_body(transfer, REX_MSG_ENTRY_START, &entry_body);
        rex_buf_free(&entry_body);
    }
    transfer->limits.max_envelope_bytes = envelope_limit - 1U;
    rex_buf_init(&input);
    CHECK(rex_buf_append(&input, frame.data, frame.len, NULL) == REX_OK);
    CHECK(rex_transfer_process(transfer, &input, 4U, rex_time_from_ms(1U), NULL) == REX_OK);
    CHECK(input.len == frame.len && rex_transfer_failed(transfer));
    CHECK(transfer->bytes == 0U);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "bad_request");
    rex_arena_reset(&arena);
    rex_buf_free(&input);
    rex_transfer_free(transfer);
    CHECK(fixture_remove(destination) == 0 && fixture_rmdir(directory) == 0);
    rex_buf_free(&frame);
    rex_buf_free(&raw_body);
}

static void test_import_same_instance_overlap_rejected(void)
{
    char directory[200];
    char path[256];
    test_io io;
    rex_wire_ImportOpen open;
    rex_wire_Root root;
    rex_wire_ErrorReply error;
    rex_arena arena;
    rex_transfer *transfer;

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    snprintf(path, sizeof(path), "%s%csource", directory, fixture_separator());
    CHECK(fixture_create_file(path) == 0);
    memset(&io, 0, sizeof(io));
    memset(&open, 0, sizeof(open));
    memset(&root, 0, sizeof(root));
    root.name = rt_str("source");
    root.kind = REX_WIRE_ROOT_KIND_FILE;
    root.has_source_path = REX_TRUE;
    root.source_path = rt_str(path);
    open.transfer_id = rt_str("overlap-test");
    open.destination = rt_str(path);
    open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_MERGE;
    open.roots.items = &root;
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("daemon/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;

    transfer = open_import_raw(&io, &open);
    rex_arena_init(&arena);
    decode_error(transfer, &error, &arena, "transfer_destination_exists");
    rex_arena_reset(&arena);
    rex_transfer_free(transfer);
    CHECK(fixture_remove(path) == 0 && fixture_rmdir(directory) == 0);
}

static void test_import_open_rejections(void)
{
    test_io io;
    rex_wire_ImportOpen open;
    rex_wire_Root roots[2];
    rex_wire_ErrorReply error;
    rex_arena arena;
    rex_transfer *transfer;
    char bad_utf8[] = {(char)0xC0, (char)0x80};
    char directory[200];

    CHECK(fixture_tempdir(directory, sizeof(directory)) == 0);
    memset(&io, 0, sizeof(io));
    memset(&open, 0, sizeof(open));
    memset(roots, 0, sizeof(roots));
    roots[0].name = rt_str("first");
    roots[0].kind = REX_WIRE_ROOT_KIND_FILE;
    roots[1].name = rt_str("second");
    roots[1].kind = REX_WIRE_ROOT_KIND_FILE;
    open.transfer_id = rt_str("reject-test");
    open.destination = rt_str(directory);
    open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
    open.overwrite = REX_WIRE_TRANSFER_OVERWRITE_MERGE;
    open.create_parent = REX_TRUE;
    open.roots.items = &roots[0];
    open.roots.count = 1U;
    open.source_endpoint_id = rt_str("other/instance");
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;

    rex_arena_init(&arena);

    open.compression = REX_WIRE_TRANSFER_COMPRESSION_ZSTD;
    transfer = open_import_raw(&io, &open);
    decode_error(transfer, &error, &arena, "transfer_compression_unsupported");
    rex_transfer_free(transfer);
    open.compression = REX_WIRE_TRANSFER_COMPRESSION_NONE;

    open.roots.count = 0U;
    transfer = open_import_raw(&io, &open);
    decode_error(transfer, &error, &arena, "transfer_limit_exceeded");
    rex_transfer_free(transfer);
    open.roots.count = 1U;

    open.destination = rt_str("relative");
    transfer = open_import_raw(&io, &open);
    decode_error(transfer, &error, &arena, "transfer_path_not_absolute");
    rex_transfer_free(transfer);
    open.destination = rt_str(directory);

    open.destination.data = bad_utf8;
    open.destination.len = sizeof(bad_utf8);
    transfer = open_import_raw(&io, &open);
    decode_error(transfer, &error, &arena, "transfer_destination_unsupported");
    rex_transfer_free(transfer);
    open.destination = rt_str(directory);

    open.roots.items = roots;
    open.roots.count = 2U;
    open.mode = REX_WIRE_TRANSFER_MODE_EXACT;
    transfer = open_import_raw(&io, &open);
    decode_error(transfer, &error, &arena, "bad_request");
    rex_transfer_free(transfer);

    roots[1].name = rt_str("first");
    open.mode = REX_WIRE_TRANSFER_MODE_INTO_DIRECTORY;
    open.roots.count = 2U;
    transfer = open_import_raw(&io, &open);
    decode_error(transfer, &error, &arena, "transfer_destination_exists");
    rex_transfer_free(transfer);

    rex_arena_reset(&arena);
    CHECK(fixture_rmdir(directory) == 0);
}

static void test_exclude_glob_matching(void)
{
    typedef struct {
        const char *pattern;
        const char *path;
        int matches;
    } glob_case;
    static const glob_case cases[] = {
        {"*.tmp", "file.tmp", 1},
        {"*.tmp", "dir/file.tmp", 0},
        {"**/*.tmp", "dir/file.tmp", 1},
        {"a?c", "abc", 1},
        {"a?c", "a/c", 0},
        {"file[0-9].txt", "file7.txt", 1},
        {"file[!0-9].txt", "filex.txt", 1},
        {"file[!0-9].txt", "file7.txt", 0},
        {"**/cache/**", "a/cache/x", 1},
        {"**/cache/**", "a/notcache/x", 0},
        {"literal\\*.txt", "literal*.txt", 1},
        {"literal\\*.txt", "literalX.txt", 0}
    };
    static const char *valid_patterns[] =
        {"*.tmp", "**/*.tmp", "file[0-9].txt", "file[!0-9].txt", "literal\\*.txt"};
    static const char *invalid_patterns[] = {"bad[", "bad\\", "{a,b}", "[[:alpha:]]"};
    unsigned index;

    for (index = 0U; index < REX_ARRAY_SIZE(cases); ++index) {
        CHECK(rex_transfer_test_exclude_pattern_valid(cases[index].pattern));
        CHECK(
            rex_transfer_test_exclude_match(cases[index].pattern, cases[index].path)
            == cases[index].matches
        );
    }
    for (index = 0U; index < REX_ARRAY_SIZE(valid_patterns); ++index)
        CHECK(rex_transfer_test_exclude_pattern_valid(valid_patterns[index]));
    for (index = 0U; index < REX_ARRAY_SIZE(invalid_patterns); ++index)
        CHECK(!rex_transfer_test_exclude_pattern_valid(invalid_patterns[index]));
    CHECK(!rex_transfer_test_exclude_pattern_valid(NULL));
    CHECK(!rex_transfer_test_exclude_match(NULL, "file"));
    CHECK(!rex_transfer_test_exclude_match("*", NULL));
}

int main(void)
{
    RUN_TEST(test_error_delivery);
    RUN_TEST(test_conversion_error_classification);
    RUN_TEST(test_decode_error_classification);
    RUN_TEST(test_source_read_failures);
    RUN_TEST(test_source_directory_close_failure);
    RUN_TEST(test_export_entry_size_change_warns);
    RUN_TEST(test_export_entry_limit);
    RUN_TEST(test_import_entry_limit);
    RUN_TEST(test_close_failure_backpressure);
    RUN_TEST(test_short_write_and_cleanup_error);
    RUN_TEST(test_parent_creation_failure);
    RUN_TEST(test_destination_path_normalization);
    RUN_TEST(test_replace_partial_removal);
    RUN_TEST(test_replace_directory_removal_failure);
    RUN_TEST(test_destination_directory_close_failure);
    RUN_TEST(test_entry_size_is_an_initial_hint);
    RUN_TEST(test_committed_and_warnings_without_allocations);
    RUN_TEST(test_completion_snapshot_without_allocations);
    RUN_TEST(test_peer_error_preserved_during_cleanup);
    RUN_TEST(test_import_terminal_encoding_fallback);
    RUN_TEST(test_root_and_terminal_input_order);
    RUN_TEST(test_unsendable_error);
    RUN_TEST(test_import_peer_error_encoding_failure);
    RUN_TEST(test_completion_delivery);
    RUN_TEST(test_peer_failure_during_completion);
    RUN_TEST(test_completion_timeout);
    RUN_TEST(test_destination_symlink_policy);
    RUN_TEST(test_resolve_destination_entry);
    RUN_TEST(test_import_does_not_traverse_inner_symlink);
    RUN_TEST(test_path_component_rules);
    RUN_TEST(test_import_root_path_limit_boundary);
    RUN_TEST(test_import_too_long_root_rejected);
    RUN_TEST(test_import_nested_path_limit_boundary);
    RUN_TEST(test_export_path_limit_boundaries);
    RUN_TEST(test_export_plan_limit_boundary);
    RUN_TEST(test_import_terminal_reserve_clamp);
    RUN_TEST(test_import_envelope_limit_boundary);
    RUN_TEST(test_import_same_instance_overlap_rejected);
    RUN_TEST(test_import_open_rejections);
    RUN_TEST(test_exclude_glob_matching);
    puts("transfer tests passed");
    return 0;
}
