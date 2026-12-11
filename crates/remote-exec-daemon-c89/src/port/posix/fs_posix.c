#include "rex/rex_fs.h"
#include "rex/rex_fs_test.h"
#include "rex/rex_log.h"
#include "rex/rex_text.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

struct rex_fs_file {
    int fd;
};

struct rex_fs_dir {
    DIR *dir;
    char *path;
};

#if defined(REX_PORT_TEST)
static int fs_test_fail_close_dir;

void rex_fs_test_fail_close_dir(int enabled)
{
    fs_test_fail_close_dir = enabled;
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
    return REX_FS_REASON_OTHER;
}
#endif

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

static rex_result fail_errno(rex_fs_error *err, int value)
{
    rex_fs_reason reason = reason_from_errno(value);

    fs_error_set(err, reason, REX_FS_NATIVE_ERRNO, value);
    return result_from_reason(reason);
}

static void fill_meta(const struct stat *st, rex_fs_meta *out)
{
    out->size = (st->st_size > 0) ? (rex_u64)st->st_size : 0U;
    out->mode = (rex_u32)(st->st_mode & 07777U);
    if (S_ISREG(st->st_mode))
        out->kind = REX_FS_KIND_FILE;
    else if (S_ISDIR(st->st_mode))
        out->kind = REX_FS_KIND_DIRECTORY;
    else if (S_ISLNK(st->st_mode))
        out->kind = REX_FS_KIND_SYMLINK;
    else
        out->kind = REX_FS_KIND_OTHER;
}

rex_result rex_fs_lstat(const char *path, rex_fs_meta *out, rex_fs_error *err)
{
    struct stat st;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    if (lstat(path, &st) != 0)
        return fail_errno(err, errno);
    fill_meta(&st, out);
    return REX_OK;
}

rex_result rex_fs_stat(const char *path, rex_fs_meta *out, rex_fs_error *err)
{
    struct stat st;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    if (stat(path, &st) != 0)
        return fail_errno(err, errno);
    fill_meta(&st, out);
    return REX_OK;
}

rex_result rex_fs_realpath(const char *path, char *out, rex_size capacity, rex_fs_error *err)
{
    char resolved[PATH_MAX];
    rex_size length;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL || capacity == 0U) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    if (strlen(path) >= PATH_MAX) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_IO;
    }
    if (realpath(path, resolved) == NULL)
        return fail_errno(err, errno);
    length = strlen(resolved);
    if (length >= capacity) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_IO;
    }
    memcpy(out, resolved, length + 1U);
    return REX_OK;
}

rex_result
rex_fs_resolve_absolute(const char *path, char *out, rex_size capacity, rex_fs_error *err)
{
    char *work;
    const char *cursor;
    rex_size length = 1U;
    rex_result result = REX_OK;

    rex_fs_error_clear(err);
    if (path == NULL || path[0] != '/' || out == NULL || capacity < 2U) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    work = (char *)malloc(strlen(path) + 1U);
    if (work == NULL) {
        fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_NOMEM;
    }
    strcpy(work, path);
    out[0] = '/';
    out[1] = '\0';
    cursor = work;
    /* Resolve each existing component before interpreting a later '..'.
       Missing components may be cancelled by '..', after which following
       components can exist again and must still be resolved. */
    while (*cursor != '\0') {
        const char *start;
        rex_size part;
        char resolved[PATH_MAX];

        while (*cursor == '/')
            ++cursor;
        if (*cursor == '\0')
            break;
        start = cursor;
        while (*cursor != '\0' && *cursor != '/')
            ++cursor;
        part = (rex_size)(cursor - start);
        if (part == 1U && start[0] == '.')
            continue;
        if (part == 2U && start[0] == '.' && start[1] == '.') {
            while (length > 1U && out[length - 1U] != '/')
                --length;
            if (length > 1U)
                --length;
            out[length] = '\0';
            continue;
        }
        if (length + (length > 1U ? 1U : 0U) + part + 1U > capacity) {
            fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
            result = REX_ERR_IO;
            break;
        }
        if (length > 1U)
            out[length++] = '/';
        memcpy(out + length, start, part);
        length += part;
        out[length] = '\0';
        if (realpath(out, resolved) != NULL) {
            length = strlen(resolved);
            if (length >= capacity) {
                fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
                result = REX_ERR_IO;
                break;
            }
            memcpy(out, resolved, length + 1U);
        } else if (errno != ENOENT) {
            result = fail_errno(err, errno);
            break;
        }
    }
    free(work);
    return result;
}

rex_result rex_fs_resolve_entry(const char *path, char *out, rex_size capacity, rex_fs_error *err)
{
    char parent[PATH_MAX + 1U];
    rex_size length;
    rex_size base;
    const char *leaf;
    rex_result result;

    rex_fs_error_clear(err);
    if (path == NULL || path[0] != '/' || out == NULL || capacity == 0U) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    length = strlen(path);
    while (length > 1U && path[length - 1U] == '/')
        --length;
    leaf = path + length;
    while (leaf > path && leaf[-1] != '/')
        --leaf;
    if (leaf == path + length || (length - (rex_size)(leaf - path) == 1U && leaf[0] == '.')
        || (length - (rex_size)(leaf - path) == 2U && leaf[0] == '.' && leaf[1] == '.'))
        return rex_fs_resolve_absolute(path, out, capacity, err);
    base = (rex_size)(leaf - path);
    if (length + 2U > sizeof(parent)) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_IO;
    }
    memcpy(parent, path, base);
    parent[base] = '\0';
    /* Keep the leaf in the same scratch buffer before out can overwrite
       path. The extra byte separates the parent and leaf terminators. */
    length -= base;
    memcpy(parent + base + 1U, leaf, length);
    parent[base + 1U + length] = '\0';
    leaf = parent + base + 1U;
    result = rex_fs_resolve_absolute(parent, out, capacity, err);
    if (result != REX_OK)
        return result;
    base = strlen(out);
    if (base + (base > 1U ? 1U : 0U) + length + 1U > capacity) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_IO;
    }
    if (base != 1U)
        out[base++] = '/';
    memcpy(out + base, leaf, length);
    out[base + length] = '\0';
    return REX_OK;
}

/* File operations only ever expose regular files. Opening with O_NONBLOCK
   keeps a path that changed into a FIFO or device after rex_fs_stat from
   stalling the event loop, and fstat rejects it before any I/O. */
static rex_result
open_regular(const char *path, int flags, int mode, rex_fs_file **out, rex_fs_error *err)
{
    struct stat status;
    rex_fs_file *file;
    int fd;

    fd = open(path, flags | O_NONBLOCK, (mode_t)mode);
    if (fd < 0)
        return fail_errno(err, errno);
    if (fstat(fd, &status) != 0) {
        int saved = errno;

        (void)close(fd);
        return fail_errno(err, saved);
    }
    if (!S_ISREG(status.st_mode)) {
        (void)close(fd);
        fs_error_set(err, REX_FS_REASON_UNSUPPORTED, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_UNSUPPORTED;
    }
    file = (rex_fs_file *)calloc(1U, sizeof(*file));
    if (file == NULL) {
        (void)close(fd);
        fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_NOMEM;
    }
    file->fd = fd;
    *out = file;
    return REX_OK;
}

rex_result rex_fs_open_read(const char *path, rex_fs_file **out, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL || out == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *out = NULL;
    return open_regular(path, O_RDONLY, 0, out, err);
}

rex_result rex_fs_open_write(const char *path, rex_fs_file **out, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL || out == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *out = NULL;
    return open_regular(path, O_WRONLY | O_CREAT | O_TRUNC, 0666, out, err);
}

rex_result
rex_fs_read(rex_fs_file *file, void *data, rex_size capacity, rex_size *got, rex_fs_error *err)
{
    ssize_t result;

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
    /* Every installed handler requests shutdown, so EINTR yields instead of
       repeating a call that may block again. */
    result = read(file->fd, data, capacity);
    if (result < 0 && errno == EINTR)
        return REX_ERR_INTERRUPTED;
    if (result < 0)
        return fail_errno(err, errno);
    *got = (rex_size)result;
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
    ssize_t result;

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
    result = write(file->fd, data, len);
    if (result < 0 && errno == EINTR)
        return REX_ERR_INTERRUPTED;
    if (result < 0)
        return fail_errno(err, errno);
    *written = (rex_size)result;
    return REX_OK;
}

rex_result rex_fs_close_file(rex_fs_file *file, rex_fs_error *err)
{
    int result;
    int saved;

    rex_fs_error_clear(err);
    if (file == NULL)
        return REX_OK;
    /* close may have consumed the descriptor even on EINTR. Never retry it. */
    result = close(file->fd);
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
    rex_fs_error_clear(err);
    if (path == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    if (mkdir(path, (mode_t)(mode & 07777U)) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_rmdir(const char *path, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    if (rmdir(path) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_unlink(const char *path, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
#if defined(REX_TRANSFER_TEST)
    if (fs_transfer_unlink_remaining != 0U && --fs_transfer_unlink_remaining == 0U)
        return fail_errno(err, EIO);
#endif
    if (unlink(path) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_readlink(const char *path, char *out, rex_size capacity, rex_fs_error *err)
{
    ssize_t length;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL || capacity < 2U) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    length = readlink(path, out, capacity - 1U);
    if (length < 0)
        return fail_errno(err, errno);
    if ((rex_size)length >= capacity) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_IO;
    }
    out[length] = '\0';
    return REX_OK;
}

rex_result rex_fs_symlink(const char *target, const char *path, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (target == NULL || path == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    if (symlink(target, path) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_chmod(const char *path, rex_u32 mode, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    if (chmod(path, (mode_t)(mode & 07777U)) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_opendir(const char *path, rex_fs_dir **out, rex_fs_error *err)
{
    rex_fs_dir *dir;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *out = NULL;
    dir = (rex_fs_dir *)calloc(1U, sizeof(*dir));
    if (dir == NULL) {
        fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_NOMEM;
    }
    dir->dir = opendir(path);
    if (dir->dir == NULL) {
        int saved = errno;

        free(dir);
        return fail_errno(err, saved);
    }
    dir->path = (char *)malloc(strlen(path) + 1U);
    if (dir->path == NULL) {
        closedir(dir->dir);
        free(dir);
        fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_NOMEM;
    }
    strcpy(dir->path, path);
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
    struct dirent *entry;

    rex_fs_error_clear(err);
    if (dir == NULL || name == NULL || meta == NULL || has_entry == NULL) {
        fs_error_set(err, REX_FS_REASON_INVALID, REX_FS_NATIVE_NONE, 0);
        return REX_ERR_INVALID;
    }
    *has_entry = 0;
    for (;;) {
        char *full;
        rex_size full_capacity;
        struct stat st;
        rex_text path_text;

        errno = 0;
        entry = readdir(dir->dir);
        if (entry == NULL) {
            if (errno != 0)
                return fail_errno(err, errno);
            return REX_OK;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        if (strlen(entry->d_name) + 1U > capacity) {
            fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
            return REX_ERR_IO;
        }
        full_capacity = strlen(dir->path) + strlen(entry->d_name) + 2U;
        full = (char *)malloc(full_capacity);
        if (full == NULL) {
            fs_error_set(err, REX_FS_REASON_NOMEM, REX_FS_NATIVE_NONE, 0);
            return REX_ERR_NOMEM;
        }
        rex_text_init(&path_text, full, full_capacity);
        if (!rex_text_append(&path_text, dir->path) || !rex_text_append_char(&path_text, '/')
            || !rex_text_append(&path_text, entry->d_name)) {
            free(full);
            fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, REX_FS_NATIVE_NONE, 0);
            return REX_ERR_IO;
        }
        if (lstat(full, &st) != 0) {
            int saved = errno;

            free(full);
            return fail_errno(err, saved);
        }
        free(full);
        fill_meta(&st, meta);
        strcpy(name, entry->d_name);
        *has_entry = 1;
        return REX_OK;
    }
}

rex_result rex_fs_close_dir(rex_fs_dir *dir, rex_fs_error *err)
{
    int result = 0;
    int saved = 0;

    rex_fs_error_clear(err);
    if (dir == NULL)
        return REX_OK;
    if (dir->dir != NULL) {
        result = closedir(dir->dir);
        saved = errno;
#if defined(REX_PORT_TEST)
        if (result == 0 && fs_test_fail_close_dir) {
            result = -1;
            saved = EIO;
        }
#endif
    }
    free(dir->path);
    free(dir);
    return result == 0 ? REX_OK : fail_errno(err, saved);
}

int rex_fs_name_equal(const char *left, const char *right)
{
    if (left == NULL || right == NULL)
        return left == right;
    return strcmp(left, right) == 0;
}

static int next_component(const char **cursor, const char **start, rex_size *length)
{
    const char *value = *cursor;

    while (*value == '/')
        ++value;
    if (*value == '\0') {
        *cursor = value;
        return 0;
    }
    *start = value;
    while (*value != '\0' && *value != '/')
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
        int has_left = next_component(&left_cursor, &left_component, &left_length);
        int has_right = next_component(&right_cursor, &right_component, &right_length);

        if (!has_left || !has_right)
            return 1;
        if (left_length != right_length
            || memcmp(left_component, right_component, left_length) != 0)
            return 0;
    }
}
