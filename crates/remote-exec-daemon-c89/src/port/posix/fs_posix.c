#include "rex/rex_fs.h"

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

void rex_fs_error_clear(rex_fs_error *err)
{
    if (err == NULL)
        return;
    err->reason = REX_FS_REASON_NONE;
    err->native = 0;
}

static void fs_error_set(rex_fs_error *err, rex_fs_reason reason, int native)
{
    if (err == NULL)
        return;
    err->reason = reason;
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

    fs_error_set(err, reason, value);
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
    if (path == NULL || out == NULL)
        return REX_ERR_INVALID;
    if (lstat(path, &st) != 0)
        return fail_errno(err, errno);
    fill_meta(&st, out);
    return REX_OK;
}

rex_result rex_fs_stat(const char *path, rex_fs_meta *out, rex_fs_error *err)
{
    struct stat st;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL)
        return REX_ERR_INVALID;
    if (stat(path, &st) != 0)
        return fail_errno(err, errno);
    fill_meta(&st, out);
    return REX_OK;
}

static rex_result lexical_absolute(
    const char *path,
    char *out,
    rex_size capacity,
    rex_fs_error *err
)
{
    const char *cursor;
    rex_size length = 0U;

    rex_fs_error_clear(err);
    if (path == NULL || path[0] != '/') {
        fs_error_set(err, REX_FS_REASON_INVALID, 0);
        return REX_ERR_INVALID;
    }
    if (capacity < 2U) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, 0);
        return REX_ERR_IO;
    }
    out[length++] = '/';
    cursor = path;
    while (*cursor != '\0') {
        const char *start;
        rex_size part;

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
            if (length > 1U) {
                while (length > 1U && out[length - 1U] != '/')
                    --length;
                if (length > 1U)
                    --length;
            }
            continue;
        }
        if (length + part + 2U > capacity) {
            fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, 0);
            return REX_ERR_IO;
        }
        if (length > 1U)
            out[length++] = '/';
        memcpy(out + length, start, part);
        length += part;
    }
    if (length > 1U && out[length - 1U] == '/')
        --length;
    out[length] = '\0';
    return REX_OK;
}

rex_result rex_fs_realpath(
    const char *path,
    char *out,
    rex_size capacity,
    rex_fs_error *err
)
{
    char resolved[PATH_MAX];
    rex_size length;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL || capacity == 0U)
        return REX_ERR_INVALID;
    if (strlen(path) >= PATH_MAX) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, 0);
        return REX_ERR_IO;
    }
    if (realpath(path, resolved) == NULL)
        return fail_errno(err, errno);
    length = strlen(resolved);
    if (length >= capacity) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, 0);
        return REX_ERR_IO;
    }
    memcpy(out, resolved, length + 1U);
    return REX_OK;
}

rex_result rex_fs_resolve_absolute(
    const char *path,
    char *out,
    rex_size capacity,
    rex_fs_error *err
)
{
    char *work;
    char *suffix;
    rex_size path_capacity;
    rex_result result;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL || capacity == 0U)
        return REX_ERR_INVALID;
    path_capacity = strlen(path) + 2U;
    work = (char *)malloc(path_capacity);
    suffix = (char *)malloc(path_capacity);
    if (work == NULL || suffix == NULL) {
        free(work);
        free(suffix);
        fs_error_set(err, REX_FS_REASON_NOMEM, 0);
        return REX_ERR_NOMEM;
    }
    result = lexical_absolute(path, work, path_capacity, err);
    if (result != REX_OK) {
        free(work);
        free(suffix);
        return result;
    }
    suffix[0] = '\0';
    for (;;) {
        char resolved[PATH_MAX];

        if (strlen(work) >= PATH_MAX)
            errno = ENAMETOOLONG;
        else if (realpath(work, resolved) != NULL) {
            rex_size base = strlen(resolved);
            rex_size tail = strlen(suffix);

            if (base + tail >= capacity) {
                free(work);
                free(suffix);
                fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, 0);
                return REX_ERR_IO;
            }
            memcpy(out, resolved, base);
            memcpy(out + base, suffix, tail + 1U);
            free(work);
            free(suffix);
            return REX_OK;
        }
        if (errno != ENOENT && errno != ENOTDIR) {
            int saved = errno;

            free(work);
            free(suffix);
            return fail_errno(err, saved);
        }
        {
            char *slash = strrchr(work, '/');
            char *component;
            rex_size component_len;
            char *next;

            if (slash == NULL) {
                free(work);
                free(suffix);
                fs_error_set(err, REX_FS_REASON_NOT_FOUND, 0);
                return REX_ERR_IO;
            }
            component = slash + 1;
            component_len = strlen(component);
            next = (char *)malloc(path_capacity);
            if (next == NULL) {
                free(work);
                free(suffix);
                fs_error_set(err, REX_FS_REASON_NOMEM, 0);
                return REX_ERR_NOMEM;
            }
            if (component_len == 0U) {
                if (slash == work) {
                    free(next);
                    free(work);
                    free(suffix);
                    fs_error_set(err, REX_FS_REASON_NOT_FOUND, 0);
                    return REX_ERR_IO;
                }
                *slash = '\0';
                free(next);
                continue;
            }
            if (1U + component_len + strlen(suffix) + 1U > path_capacity) {
                free(next);
                free(work);
                free(suffix);
                fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, 0);
                return REX_ERR_IO;
            }
            next[0] = '/';
            memcpy(next + 1U, component, component_len);
            memcpy(next + 1U + component_len, suffix, strlen(suffix) + 1U);
            strcpy(suffix, next);
            free(next);
            if (slash == work)
                work[1] = '\0';
            else
                *slash = '\0';
        }
    }
}

rex_result rex_fs_open_read(
    const char *path,
    rex_fs_file **out,
    rex_fs_error *err
)
{
    rex_fs_file *file;
    int fd;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL)
        return REX_ERR_INVALID;
    *out = NULL;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return fail_errno(err, errno);
    file = (rex_fs_file *)calloc(1U, sizeof(*file));
    if (file == NULL) {
        close(fd);
        fs_error_set(err, REX_FS_REASON_NOMEM, 0);
        return REX_ERR_NOMEM;
    }
    file->fd = fd;
    *out = file;
    return REX_OK;
}

rex_result rex_fs_open_write(
    const char *path,
    rex_fs_file **out,
    rex_fs_error *err
)
{
    rex_fs_file *file;
    int fd;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL)
        return REX_ERR_INVALID;
    *out = NULL;
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return fail_errno(err, errno);
    file = (rex_fs_file *)calloc(1U, sizeof(*file));
    if (file == NULL) {
        close(fd);
        fs_error_set(err, REX_FS_REASON_NOMEM, 0);
        return REX_ERR_NOMEM;
    }
    file->fd = fd;
    *out = file;
    return REX_OK;
}

rex_result rex_fs_read(
    rex_fs_file *file,
    void *data,
    rex_size capacity,
    rex_size *got,
    rex_fs_error *err
)
{
    ssize_t result;

    rex_fs_error_clear(err);
    if (file == NULL || got == NULL || (data == NULL && capacity != 0U))
        return REX_ERR_INVALID;
    *got = 0U;
    do {
        result = read(file->fd, data, capacity);
    } while (result < 0 && errno == EINTR);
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
    if (file == NULL || written == NULL || (data == NULL && len != 0U))
        return REX_ERR_INVALID;
    *written = 0U;
    do {
        result = write(file->fd, data, len);
    } while (result < 0 && errno == EINTR);
    if (result < 0)
        return fail_errno(err, errno);
    *written = (rex_size)result;
    return REX_OK;
}

void rex_fs_close_file(rex_fs_file *file)
{
    if (file == NULL)
        return;
    close(file->fd);
    free(file);
}

rex_result rex_fs_mkdir(const char *path, rex_u32 mode, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL)
        return REX_ERR_INVALID;
    if (mkdir(path, (mode_t)(mode & 07777U)) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_rmdir(const char *path, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL)
        return REX_ERR_INVALID;
    if (rmdir(path) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_unlink(const char *path, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL)
        return REX_ERR_INVALID;
    if (unlink(path) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_readlink(
    const char *path,
    char *out,
    rex_size capacity,
    rex_fs_error *err
)
{
    ssize_t length;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL || capacity < 2U)
        return REX_ERR_INVALID;
    length = readlink(path, out, capacity - 1U);
    if (length < 0)
        return fail_errno(err, errno);
    if ((rex_size)length >= capacity) {
        fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, 0);
        return REX_ERR_IO;
    }
    out[length] = '\0';
    return REX_OK;
}

rex_result rex_fs_symlink(
    const char *target,
    const char *path,
    rex_fs_error *err
)
{
    rex_fs_error_clear(err);
    if (target == NULL || path == NULL)
        return REX_ERR_INVALID;
    if (symlink(target, path) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_chmod(const char *path, rex_u32 mode, rex_fs_error *err)
{
    rex_fs_error_clear(err);
    if (path == NULL)
        return REX_ERR_INVALID;
    if (chmod(path, (mode_t)(mode & 07777U)) != 0)
        return fail_errno(err, errno);
    return REX_OK;
}

rex_result rex_fs_opendir(
    const char *path,
    rex_fs_dir **out,
    rex_fs_error *err
)
{
    rex_fs_dir *dir;

    rex_fs_error_clear(err);
    if (path == NULL || out == NULL)
        return REX_ERR_INVALID;
    *out = NULL;
    dir = (rex_fs_dir *)calloc(1U, sizeof(*dir));
    if (dir == NULL) {
        fs_error_set(err, REX_FS_REASON_NOMEM, 0);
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
        fs_error_set(err, REX_FS_REASON_NOMEM, 0);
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
    if (dir == NULL || name == NULL || meta == NULL || has_entry == NULL)
        return REX_ERR_INVALID;
    *has_entry = 0;
    for (;;) {
        char *full;
        rex_size full_capacity;
        struct stat st;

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
            fs_error_set(err, REX_FS_REASON_NAME_TOO_LONG, 0);
            return REX_ERR_IO;
        }
        full_capacity = strlen(dir->path) + strlen(entry->d_name) + 2U;
        full = (char *)malloc(full_capacity);
        if (full == NULL) {
            fs_error_set(err, REX_FS_REASON_NOMEM, 0);
            return REX_ERR_NOMEM;
        }
        snprintf(full, full_capacity, "%s/%s", dir->path, entry->d_name);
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

void rex_fs_close_dir(rex_fs_dir *dir)
{
    if (dir == NULL)
        return;
    if (dir->dir != NULL)
        closedir(dir->dir);
    free(dir->path);
    free(dir);
}

int rex_fs_name_equal(const char *left, const char *right)
{
    if (left == NULL || right == NULL)
        return left == right;
    return strcmp(left, right) == 0;
}

static int next_component(
    const char **cursor,
    const char **start,
    rex_size *length
)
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
