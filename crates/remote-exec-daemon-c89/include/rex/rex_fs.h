#ifndef REX_FS_H
#define REX_FS_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"

typedef enum {
    REX_FS_KIND_OTHER = 0,
    REX_FS_KIND_FILE,
    REX_FS_KIND_DIRECTORY,
    REX_FS_KIND_SYMLINK
} rex_fs_kind;

typedef enum {
    REX_FS_REASON_NONE = 0,
    REX_FS_REASON_NOT_FOUND,
    REX_FS_REASON_EXISTS,
    REX_FS_REASON_DENIED,
    REX_FS_REASON_NOT_DIRECTORY,
    REX_FS_REASON_IS_DIRECTORY,
    REX_FS_REASON_NAME_TOO_LONG,
    REX_FS_REASON_NO_SPACE,
    REX_FS_REASON_UNSUPPORTED,
    REX_FS_REASON_INVALID,
    REX_FS_REASON_NOMEM,
    REX_FS_REASON_OTHER
} rex_fs_reason;

typedef enum {
    REX_FS_NATIVE_NONE = 0,
    REX_FS_NATIVE_ERRNO,
    REX_FS_NATIVE_OS2
} rex_fs_native_domain;

typedef struct {
    rex_fs_reason reason;
    rex_fs_native_domain domain;
    int native;
} rex_fs_error;

typedef struct {
    rex_u64 size;
    rex_u32 mode;
    rex_fs_kind kind;
} rex_fs_meta;

typedef struct rex_fs_file rex_fs_file;
typedef struct rex_fs_dir rex_fs_dir;

void rex_fs_error_clear(rex_fs_error *err);

/* Platform path identity: case-insensitive where the host filesystem is
   case-insensitive.  Both strings are native, NUL-terminated paths/names. */
int rex_fs_name_equal(const char *left, const char *right);
int rex_fs_path_overlap(const char *left, const char *right);

rex_result rex_fs_lstat(
    const char *path,
    rex_fs_meta *out,
    rex_fs_error *err
);
rex_result rex_fs_stat(
    const char *path,
    rex_fs_meta *out,
    rex_fs_error *err
);
/* Resolves an existing path to a canonical absolute path. */
rex_result rex_fs_realpath(
    const char *path,
    char *out,
    rex_size capacity,
    rex_fs_error *err
);
/* Requires an absolute path; resolves the existing prefix and appends
   components that do not exist yet. */
rex_result rex_fs_resolve_absolute(
    const char *path,
    char *out,
    rex_size capacity,
    rex_fs_error *err
);
/* Resolves the parent of an absolute path, preserving its final entry even
   when that entry is a symlink. Missing parent components are permitted. */
rex_result rex_fs_resolve_entry(
    const char *path,
    char *out,
    rex_size capacity,
    rex_fs_error *err
);

rex_result rex_fs_open_read(
    const char *path,
    rex_fs_file **out,
    rex_fs_error *err
);
rex_result rex_fs_open_write(
    const char *path,
    rex_fs_file **out,
    rex_fs_error *err
);
rex_result rex_fs_read(
    rex_fs_file *file,
    void *data,
    rex_size capacity,
    rex_size *got,
    rex_fs_error *err
);
rex_result rex_fs_write(
    rex_fs_file *file,
    const void *data,
    rex_size len,
    rex_size *written,
    rex_fs_error *err
);
/* Consumes the handle even when close fails. NULL is a successful no-op. */
rex_result rex_fs_close_file(rex_fs_file *file, rex_fs_error *err);

rex_result rex_fs_mkdir(
    const char *path,
    rex_u32 mode,
    rex_fs_error *err
);
rex_result rex_fs_rmdir(const char *path, rex_fs_error *err);
rex_result rex_fs_unlink(const char *path, rex_fs_error *err);
rex_result rex_fs_readlink(
    const char *path,
    char *out,
    rex_size capacity,
    rex_fs_error *err
);
rex_result rex_fs_symlink(
    const char *target,
    const char *path,
    rex_fs_error *err
);
rex_result rex_fs_chmod(
    const char *path,
    rex_u32 mode,
    rex_fs_error *err
);

rex_result rex_fs_opendir(
    const char *path,
    rex_fs_dir **out,
    rex_fs_error *err
);
/* Returns REX_OK with *has_entry = 0 at the end of the directory. */
rex_result rex_fs_readdir(
    rex_fs_dir *dir,
    char *name,
    rex_size capacity,
    rex_fs_meta *meta,
    int *has_entry,
    rex_fs_error *err
);
void rex_fs_close_dir(rex_fs_dir *dir);

#endif
