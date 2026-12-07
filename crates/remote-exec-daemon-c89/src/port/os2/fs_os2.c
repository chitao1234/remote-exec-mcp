#define INCL_DOS
#define INCL_DOSERRORS
#define INCL_DOSNLS
#include <os2.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_fs.h"
#include "rex/rex_fs_test.h"
#include "rex/rex_log.h"

struct rex_fs_file {
    FILE *file;
};

struct rex_fs_dir {
    HDIR hdir;
    FILEFINDBUF3 buffer;
    ULONG count;
    int first;
    char *spec;
};

#if defined(REX_PORT_TEST)
static int fs_test_fail_close_dir;
static int fs_test_fail_opendir_alloc;
static int fs_test_fail_readdir_stage;
static APIRET fs_test_fail_readdir_native;

void rex_fs_test_fail_close_dir(int enabled)
{
    fs_test_fail_close_dir = enabled;
}

void rex_fs_test_fail_opendir_alloc(int stage)
{
    fs_test_fail_opendir_alloc = stage;
}

void rex_fs_test_fail_readdir(int stage, int native)
{
    fs_test_fail_readdir_stage = stage;
    fs_test_fail_readdir_native = (APIRET)native;
}
#endif

#if defined(REX_TRANSFER_TEST)
static int fs_transfer_fail_read;
static int fs_transfer_fail_close;
static int fs_transfer_write_stage;
static rex_size fs_transfer_write_prefix;
static unsigned fs_transfer_unlink_remaining;
static unsigned fs_transfer_read_calls;
static unsigned fs_transfer_close_calls;

void rex_fs_test_transfer_reset(void)
{
    fs_transfer_fail_read = fs_transfer_fail_close = fs_transfer_write_stage = 0;
    fs_transfer_write_prefix = 0U;
    fs_transfer_unlink_remaining = 0U;
    fs_transfer_read_calls = fs_transfer_close_calls = 0U;
}

void rex_fs_test_fail_next_read(void)
{
    fs_transfer_fail_read = 1;
}
void rex_fs_test_fail_next_close_file(void)
{
    fs_transfer_fail_close = 1;
}
void rex_fs_test_write_prefix_then_fail(rex_size prefix)
{
    fs_transfer_write_prefix = prefix;
    fs_transfer_write_stage = 1;
}
void rex_fs_test_fail_unlink_after(unsigned successful)
{
    fs_transfer_unlink_remaining = successful + 1U;
}
unsigned rex_fs_test_read_calls(void)
{
    return fs_transfer_read_calls;
}
unsigned rex_fs_test_close_file_calls(void)
{
    return fs_transfer_close_calls;
}
#endif

void rex_fs_error_clear(rex_fs_error *err)
{
    if (err == NULL)
        return;
    err->reason = REX_FS_REASON_NONE;
    err->domain = REX_FS_NATIVE_NONE;
    err->native = 0;
}

static void
fs_error_set(rex_fs_error *err, rex_fs_reason reason, rex_fs_native_domain domain, int native)
{
    if (err == NULL)
        return;
    err->reason = reason;
    err->domain = native != 0 ? domain : REX_FS_NATIVE_NONE;
    err->native = native;
}

static rex_fs_reason reason_from_os2(APIRET rc)
{
    switch (rc) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
        return REX_FS_REASON_NOT_FOUND;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_INVALID_ACCESS:
        return REX_FS_REASON_DENIED;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        return REX_FS_REASON_EXISTS;
    case ERROR_BUFFER_OVERFLOW:
    case ERROR_FILENAME_EXCED_RANGE:
        return REX_FS_REASON_NAME_TOO_LONG;
    case ERROR_NOT_ENOUGH_MEMORY:
        return REX_FS_REASON_NOMEM;
    case ERROR_INVALID_NAME:
        return REX_FS_REASON_INVALID;
    case ERROR_DIR_NOT_EMPTY:
        return REX_FS_REASON_OTHER;
    default:
        return REX_FS_REASON_OTHER;
    }
}

static rex_result result_from_reason(rex_fs_reason reason)
{
    switch (reason) {
    case REX_FS_REASON_NOMEM:
        return REX_ERR_NOMEM;
    case REX_FS_REASON_UNSUPPORTED:
        return REX_ERR_UNSUPPORTED;
    case REX_FS_REASON_INVALID:
        return REX_ERR_INVALID;
    default:
        return REX_ERR_IO;
    }
}

static rex_fs_reason reason_from_errno(int value)
{
    switch (value) {
    case ENOENT:
        return REX_FS_REASON_NOT_FOUND;
    case EEXIST:
        return REX_FS_REASON_EXISTS;
    case EACCES:
    case EPERM:
        return REX_FS_REASON_DENIED;
    case ENOTDIR:
        return REX_FS_REASON_NOT_DIRECTORY;
    case EISDIR:
        return REX_FS_REASON_IS_DIRECTORY;
    case ENAMETOOLONG:
        return REX_FS_REASON_NAME_TOO_LONG;
    case ENOSPC:
        return REX_FS_REASON_NO_SPACE;
    case ENOMEM:
        return REX_FS_REASON_NOMEM;
    case EINVAL:
        return REX_FS_REASON_INVALID;
    default:
        return REX_FS_REASON_OTHER;
    }
}

#if defined(REX_PORT_TEST)
rex_fs_reason rex_fs_test_reason_from_native(rex_fs_native_domain domain, int native)
{
    if (domain == REX_FS_NATIVE_ERRNO)
        return reason_from_errno(native);
    if (domain == REX_FS_NATIVE_OS2)
        return reason_from_os2((APIRET)native);
    return REX_FS_REASON_OTHER;
}
#endif

static rex_result fail_errno(rex_fs_error *err, int value)
{
    rex_fs_reason reason = reason_from_errno(value);

    fs_error_set(err, reason, REX_FS_NATIVE_ERRNO, value);
    return result_from_reason(reason);
}

static rex_result fail_os2(rex_fs_error *err, APIRET rc)
{
    rex_fs_reason reason = reason_from_os2(rc);

    fs_error_set(err, reason, REX_FS_NATIVE_OS2, (int)rc);
    return result_from_reason(reason);
}

static void fill_meta(const FILESTATUS3 *st, rex_fs_meta *out)
{
    out->size = (rex_u64)st->cbFile;
    out->mode = 0U;
    out->kind = (st->attrFile & FILE_DIRECTORY) ? REX_FS_KIND_DIRECTORY : REX_FS_KIND_FILE;
}

static rex_result query_path(const char *path, rex_fs_meta *out, rex_fs_error *err)
{
    FILESTATUS3 status;
    APIRET rc;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    memset(&status, 0, sizeof(status));
    rc = DosQueryPathInfo((PSZ)path, FIL_STANDARD, &status, sizeof(status));
    if (rc != NO_ERROR)
        return fail_os2(err, rc);
    fill_meta(&status, out);
    return REX_OK;
}

rex_result rex_fs_lstat(const char *path, rex_fs_meta *out, rex_fs_error *err)
{
    return query_path(path, out, err);
}

rex_result rex_fs_stat(const char *path, rex_fs_meta *out, rex_fs_error *err)
{
    return query_path(path, out, err);
}

rex_result rex_fs_realpath(const char *path, char *out, rex_size capacity, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL || out == NULL || capacity == 0U) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    errno = 0;
    if (_fullpath(out, path, capacity) == NULL) {
        if (errno == ERANGE) {
            fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
            return REX_ERR_IO;
        }
        if (errno != 0)
            return fail_errno(err, errno);
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_IO;
    }
    return REX_OK;
}

rex_result
rex_fs_resolve_absolute(const char *path, char *out, rex_size capacity, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL || out == NULL || capacity == 0U) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    if (!(path[0] == '\\' || (path[0] != '\0' && path[1] == ':'))) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    errno = 0;
    if (_fullpath(out, path, capacity) == NULL) {
        if (errno == ERANGE) {
            fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
            return REX_ERR_IO;
        }
        if (errno != 0)
            return fail_errno(err, errno);
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_IO;
    }
    return REX_OK;
}

rex_result rex_fs_resolve_entry(const char *path, char *out, rex_size capacity, rex_fs_error *err)
{
    /* This backend exposes no symlink entries. */
    return rex_fs_resolve_absolute(path, out, capacity, err);
}

rex_result rex_fs_open_read(const char *path, rex_fs_file **out, rex_fs_error *err)
{
    rex_fs_file *file;
    FILE *handle;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *out = NULL;
    handle = fopen(path, "rb");
    if (handle == NULL)
        return fail_errno(err, errno);
    file = (rex_fs_file *)calloc(1U, sizeof(*file));
    if (file == NULL) {
        fclose(handle);
        fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_NOMEM;
    }
    file->file = handle;
    *out = file;
    return REX_OK;
}

rex_result rex_fs_open_write(const char *path, rex_fs_file **out, rex_fs_error *err)
{
    rex_fs_file *file;
    FILE *handle;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *out = NULL;
    file = (rex_fs_file *)calloc(1U, sizeof(*file));
    if (file == NULL) {
        fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_NOMEM;
    }
    handle = fopen(path, "wb");
    if (handle == NULL) {
        int saved = errno;

        free(file);
        return fail_errno(err, saved);
    }
    file->file = handle;
    *out = file;
    return REX_OK;
}

rex_result
rex_fs_read(rex_fs_file *file, void *data, rex_size capacity, rex_size *got, rex_fs_error *err)
{
    size_t read;
    int saved;

    rex_fs_error_clear(err);
    if (file == NULL || got == NULL || (data == NULL && capacity != 0U)) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *got = 0U;
#if defined(REX_TRANSFER_TEST)
    ++fs_transfer_read_calls;
    if (fs_transfer_fail_read) {
        fs_transfer_fail_read = 0;
        return fail_errno(err, EIO);
    }
#endif
    errno = 0;
    read = fread(data, 1U, capacity, file->file);
    saved = errno;
    *got = (rex_size)read;
    if (read < capacity && ferror(file->file))
        return fail_errno(err, saved);
    return REX_OK;
}

rex_result rex_fs_write(
    rex_fs_file *file,
    const void *data,
    rex_size len,
    rex_size *written,
    rex_fs_error *err
)
{
    size_t wrote;
    int saved;

    rex_fs_error_clear(err);
    if (file == NULL || written == NULL || (data == NULL && len != 0U)) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *written = 0U;
#if defined(REX_TRANSFER_TEST)
    if (fs_transfer_write_stage == 2) {
        fs_transfer_write_stage = 0;
        return fail_errno(err, ENOSPC);
    }
    if (fs_transfer_write_stage == 1) {
        if (len > fs_transfer_write_prefix)
            len = fs_transfer_write_prefix;
        fs_transfer_write_stage = 2;
    }
#endif
    errno = 0;
    wrote = fwrite(data, 1U, len, file->file);
    saved = errno;
    *written = (rex_size)wrote;
    if (wrote < len && ferror(file->file))
        return fail_errno(err, saved);
    return REX_OK;
}

rex_result rex_fs_close_file(rex_fs_file *file, rex_fs_error *err)
{
    int result;
    int saved;

    rex_fs_error_clear(err);
    if (file == NULL)
        return REX_OK;
    errno = 0;
    result = fclose(file->file);
    saved = errno;
#if defined(REX_TRANSFER_TEST)
    ++fs_transfer_close_calls;
    if (result == 0 && fs_transfer_fail_close) {
        fs_transfer_fail_close = 0;
        result = -1;
        saved = EIO;
    }
#endif
    free(file);
    return result == 0 ? REX_OK : fail_errno(err, saved);
}

rex_result rex_fs_mkdir(const char *path, rex_u32 mode, rex_fs_error *err)
{
    APIRET rc;

    REX_UNUSED(mode);
    rex_fs_error_clear(err);
    if (path == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    rc = DosCreateDir((PSZ)path, NULL);
    if (rc != NO_ERROR) {
        /* OS/2 reports an existing directory as ACCESS_DENIED. */
        if (rc == ERROR_ACCESS_DENIED) {
            rex_fs_meta meta;
            rex_fs_error probe;

            rex_fs_error_clear(&probe);
            if (rex_fs_stat(path, &meta, &probe) == REX_OK) {
                fs_error_set(err, REX_FS_REASON_EXISTS, REX_FS_NATIVE_OS2, (int)rc);
                return REX_ERR_IO;
            }
        }
        return fail_os2(err, rc);
    }
    return REX_OK;
}

rex_result rex_fs_rmdir(const char *path, rex_fs_error *err)
{
    APIRET rc;

    rex_fs_error_clear(err);
    if (path == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    rc = DosDeleteDir((PSZ)path);
    if (rc != NO_ERROR) {
        /* OS/2 reports a non-empty (or in-use) directory as ACCESS_DENIED. */
        if (rc == ERROR_ACCESS_DENIED) {
            rex_fs_meta meta;
            rex_fs_error probe;

            rex_fs_error_clear(&probe);
            if (rex_fs_stat(path, &meta, &probe) == REX_OK && meta.kind == REX_FS_KIND_DIRECTORY) {
                fs_error_set(err, REX_FS_REASON_OTHER, REX_FS_NATIVE_OS2, (int)rc);
                return REX_ERR_IO;
            }
        }
        return fail_os2(err, rc);
    }
    return REX_OK;
}

rex_result rex_fs_unlink(const char *path, rex_fs_error *err)
{
    APIRET rc;

    rex_fs_error_clear(err);
    if (path == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
#if defined(REX_TRANSFER_TEST)
    if (fs_transfer_unlink_remaining != 0U && --fs_transfer_unlink_remaining == 0U)
        return fail_errno(err, EIO);
#endif
    rc = DosDelete((PSZ)path);
    if (rc != NO_ERROR)
        return fail_os2(err, rc);
    return REX_OK;
}

rex_result rex_fs_readlink(const char *path, char *out, rex_size capacity, rex_fs_error *err)
{
    REX_UNUSED(path);
    REX_UNUSED(out);
    REX_UNUSED(capacity);
    rex_fs_error_clear(err);
    fs_error_set(err, REX_FS_REASON_UNSUPPORTED, REX_FS_NATIVE_NONE, 0);
    return REX_ERR_UNSUPPORTED;
}

rex_result rex_fs_symlink(const char *target, const char *path, rex_fs_error *err)
{
    REX_UNUSED(target);
    REX_UNUSED(path);
    rex_fs_error_clear(err);
    fs_error_set(err, REX_FS_REASON_UNSUPPORTED, REX_FS_NATIVE_NONE, 0);
    return REX_ERR_UNSUPPORTED;
}

rex_result rex_fs_chmod(const char *path, rex_u32 mode, rex_fs_error *err)
{
    REX_UNUSED(path);
    REX_UNUSED(mode);
    rex_fs_error_clear(err);
    return REX_OK;
}

rex_result rex_fs_opendir(const char *path, rex_fs_dir **out, rex_fs_error *err)
{
    rex_fs_dir *dir;
    rex_size length;
    rex_size capacity;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *out = NULL;
    {
        rex_fs_meta meta;

        if (rex_fs_stat(path, &meta, err) == REX_OK && meta.kind != REX_FS_KIND_DIRECTORY) {
            fs_error_set(err, REX_FS_REASON_NOT_DIRECTORY, REX_FS_NATIVE_NONE, 0);
            return REX_ERR_IO;
        }
    }
    length = strlen(path);
    capacity = length + 3U;
#if defined(REX_PORT_TEST)
    if (fs_test_fail_opendir_alloc == 1) {
        fs_test_fail_opendir_alloc = 0;
        fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_NOMEM;
    }
#endif
    dir = (rex_fs_dir *)calloc(1U, sizeof(*dir));
    if (dir == NULL) {
        fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_NOMEM;
    }
#if defined(REX_PORT_TEST)
    if (fs_test_fail_opendir_alloc == 2) {
        fs_test_fail_opendir_alloc = 0;
        dir->spec = NULL;
    } else
#endif
        dir->spec = (char *)malloc(capacity);
    if (dir->spec == NULL) {
        free(dir);
        fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_NOMEM;
    }
    memcpy(dir->spec, path, length);
    if (length == 0U || (path[length - 1U] != '\\' && path[length - 1U] != '/')) {
        dir->spec[length++] = '\\';
    }
    dir->spec[length++] = '*';
    dir->spec[length] = '\0';
    dir->hdir = (HDIR)0xFFFF;
    dir->first = 1;
    *out = dir;
    return REX_OK;
}

rex_result rex_fs_readdir(
    rex_fs_dir *dir,
    char *name,
    rex_size capacity,
    rex_fs_meta *meta,
    int *has_entry,
    rex_fs_error *err
)
{
    APIRET rc;

    rex_fs_error_clear(err);
    if (dir == NULL || name == NULL || meta == NULL || has_entry == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *has_entry = 0;
    memset(&dir->buffer, 0, sizeof(dir->buffer));
    dir->count = 1U;
#if defined(REX_PORT_TEST)
    if (fs_test_fail_readdir_stage
        == (dir->first ? REX_FS_TEST_READDIR_FIRST : REX_FS_TEST_READDIR_NEXT)) {
        rc = fs_test_fail_readdir_native;
        fs_test_fail_readdir_stage = 0;
        fs_test_fail_readdir_native = NO_ERROR;
    } else
#endif
        if (dir->first) {
        HDIR hdir = (HDIR)0xFFFF;

        rc = DosFindFirst(
            dir->spec,
            &hdir,
            FILE_READONLY | FILE_HIDDEN | FILE_SYSTEM | FILE_DIRECTORY | FILE_ARCHIVED,
            &dir->buffer,
            sizeof(dir->buffer),
            &dir->count,
            FIL_STANDARD
        );
        /* A failed DosFindFirst does not publish a valid search handle. */
        if (rc == NO_ERROR) {
            dir->hdir = hdir;
            dir->first = 0;
        }
    } else {
        dir->count = 1U;
        rc = DosFindNext(dir->hdir, &dir->buffer, sizeof(dir->buffer), &dir->count);
    }
    if (rc == ERROR_NO_MORE_FILES)
        return REX_OK;
    if (rc != NO_ERROR)
        return fail_os2(err, rc);
    if (dir->count == 0U)
        return REX_OK;
    if ((rex_size)dir->buffer.cchName + 1U > capacity) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_IO;
    }
    memcpy(name, dir->buffer.achName, (rex_size)dir->buffer.cchName);
    name[dir->buffer.cchName] = '\0';
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return rex_fs_readdir(dir, name, capacity, meta, has_entry, err);
    meta->size = (rex_u64)dir->buffer.cbFile;
    meta->mode = 0U;
    meta->kind = (dir->buffer.attrFile & FILE_DIRECTORY) ? REX_FS_KIND_DIRECTORY : REX_FS_KIND_FILE;
    *has_entry = 1;
    return REX_OK;
}

rex_result rex_fs_close_dir(rex_fs_dir *dir, rex_fs_error *err)
{
    APIRET rc = NO_ERROR;

    rex_fs_error_clear(err);
    if (dir == NULL)
        return REX_OK;
    if (dir->hdir != (HDIR)0 && dir->hdir != (HDIR)0xFFFF) {
        rc = DosFindClose(dir->hdir);
#if defined(REX_PORT_TEST)
        if (rc == NO_ERROR && fs_test_fail_close_dir)
            rc = ERROR_ACCESS_DENIED;
#endif
    }
    free(dir->spec);
    free(dir);
    return rc == NO_ERROR ? REX_OK : fail_os2(err, rc);
}

static int
name_equal_length(const char *left, rex_size left_length, const char *right, rex_size right_length)
{
    COUNTRYCODE country;
    char *left_copy;
    char *right_copy;
    APIRET left_rc;
    APIRET right_rc;
    int equal;

    if (left_length != right_length)
        return 0;
    if (left_length == 0U)
        return 1;
    if (memcmp(left, right, left_length) == 0)
        return 1;
    left_copy = (char *)malloc(left_length + 1U);
    right_copy = (char *)malloc(right_length + 1U);
    if (left_copy == NULL || right_copy == NULL) {
        free(left_copy);
        free(right_copy);
        return 0;
    }
    memcpy(left_copy, left, left_length);
    left_copy[left_length] = '\0';
    memcpy(right_copy, right, right_length);
    right_copy[right_length] = '\0';
    country.country = 0U;
    country.codepage = 0U;
    left_rc = DosMapCase((ULONG)left_length, &country, left_copy);
    right_rc = DosMapCase((ULONG)right_length, &country, right_copy);
    if (left_rc != NO_ERROR || right_rc != NO_ERROR) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_WARN, "fs", "DosMapCase failed");
        rex_log_apiret(&log, (unsigned long)(left_rc != NO_ERROR ? left_rc : right_rc));
        rex_log_str(&log, "left", left_copy);
        rex_log_str(&log, "right", right_copy);
        rex_log_flush(&log);
    }
    equal =
        (left_rc == NO_ERROR && right_rc == NO_ERROR
         && memcmp(left_copy, right_copy, left_length) == 0);
    free(left_copy);
    free(right_copy);
    return equal;
}

int rex_fs_name_equal(const char *left, const char *right)
{
    if (left == NULL || right == NULL)
        return left == right;
    return name_equal_length(left, strlen(left), right, strlen(right));
}

static int next_path_component(const char **cursor, const char **start, rex_size *length)
{
    const char *value = *cursor;

    while (*value == '/' || *value == '\\')
        ++value;
    if (*value == '\0') {
        *cursor = value;
        return 0;
    }
    *start = value;
    while (*value != '\0' && *value != '/' && *value != '\\')
        ++value;
    *length = (rex_size)(value - *start);
    *cursor = value;
    return 1;
}

int rex_fs_path_overlap(const char *left, const char *right)
{
    const char *left_cursor;
    const char *right_cursor;
    const char *left_component;
    const char *right_component;
    rex_size left_length;
    rex_size right_length;

    if (left == NULL || right == NULL)
        return left == right;
    left_cursor = left;
    right_cursor = right;
    for (;;) {
        int has_left = next_path_component(&left_cursor, &left_component, &left_length);
        int has_right = next_path_component(&right_cursor, &right_component, &right_length);

        if (!has_left || !has_right)
            return 1;
        if (!name_equal_length(left_component, left_length, right_component, right_length))
            return 0;
    }
}
