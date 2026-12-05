/*
 * OS/2 filesystem adapter tests.
 *
 * Uses only the production rex_fs API.  Symlink/readlink are explicit
 * unsupported operations on OS/2; chmod is a no-op by design.
 */

#include <stdio.h>
#include <string.h>

#include "rex/rex_fs.h"
#include "rex/rex_platform.h"

static int failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

#define TEST_DIR "os2-fs-test"
#define TEST_FILE TEST_DIR "\\file.txt"
#define TEST_MISSING TEST_DIR "\\missing"

static void cleanup(void)
{
    rex_fs_error err;

    rex_fs_error_clear(&err);
    (void)rex_fs_unlink(TEST_FILE, &err);
    (void)rex_fs_unlink(TEST_DIR "\\link", &err);
    (void)rex_fs_rmdir(TEST_DIR, &err);
}

static void test_basic_io(void)
{
    rex_fs_file *file = NULL;
    rex_fs_meta meta;
    rex_fs_error err;
    char data[8];
    rex_size got = 0U;
    rex_size written = 0U;

    rex_fs_error_clear(&err);
    CHECK(rex_fs_mkdir(TEST_DIR, 0755U, &err) == REX_OK);
    CHECK(rex_fs_stat(TEST_DIR, &meta, &err) == REX_OK);
    CHECK(meta.kind == REX_FS_KIND_DIRECTORY);
    CHECK(rex_fs_mkdir(TEST_DIR, 0755U, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_EXISTS);
    CHECK(err.domain == REX_FS_NATIVE_OS2);
    CHECK(err.native != 0);

    CHECK(rex_fs_open_write(TEST_FILE, &file, &err) == REX_OK);
    CHECK(file != NULL);
    CHECK(rex_fs_write(file, "payload", 7U, &written, &err) == REX_OK);
    CHECK(written == 7U);
    CHECK(rex_fs_close_file(file, &err) == REX_OK);

    CHECK(rex_fs_stat(TEST_FILE, &meta, &err) == REX_OK);
    CHECK(meta.kind == REX_FS_KIND_FILE);
    CHECK(meta.size == 7U);

    file = NULL;
    CHECK(rex_fs_open_read(TEST_FILE, &file, &err) == REX_OK);
    CHECK(rex_fs_read(file, data, sizeof(data), &got, &err) == REX_OK);
    CHECK(got == 7U);
    CHECK(memcmp(data, "payload", 7U) == 0);
    CHECK(rex_fs_close_file(file, &err) == REX_OK);
    CHECK(rex_fs_close_file(NULL, &err) == REX_OK);
}

static void test_unsupported(void)
{
    rex_fs_error err;
    char target[32];

    rex_fs_error_clear(&err);
    CHECK(rex_fs_symlink("file.txt", TEST_DIR "\\link", &err) == REX_ERR_UNSUPPORTED);
    CHECK(err.reason == REX_FS_REASON_UNSUPPORTED);
    CHECK(err.domain == REX_FS_NATIVE_NONE);

    CHECK(rex_fs_readlink(TEST_DIR "\\link", target, sizeof(target), &err) == REX_ERR_UNSUPPORTED);
    CHECK(err.reason == REX_FS_REASON_UNSUPPORTED);

    CHECK(rex_fs_chmod(TEST_FILE, 0600U, &err) == REX_OK);
}

static void test_errors(void)
{
    rex_fs_meta meta;
    rex_fs_error err;
    rex_fs_dir *dir = NULL;

    rex_fs_error_clear(&err);
    CHECK(rex_fs_stat(TEST_MISSING, &meta, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_NOT_FOUND);
    CHECK(err.domain == REX_FS_NATIVE_OS2);
    CHECK(err.native != 0);

    CHECK(rex_fs_unlink(TEST_MISSING, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_NOT_FOUND);
    CHECK(rex_fs_rmdir(TEST_MISSING, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_NOT_FOUND);

    CHECK(rex_fs_rmdir(TEST_DIR, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_OTHER);

    CHECK(rex_fs_opendir(TEST_FILE, &dir, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_NOT_DIRECTORY);
    if (dir != NULL)
        rex_fs_close_dir(dir);

    rex_fs_error_clear(&err);
    CHECK(err.reason == REX_FS_REASON_NONE);
    CHECK(err.domain == REX_FS_NATIVE_NONE);
    CHECK(err.native == 0);

    rex_fs_close_dir(NULL);
}

static void test_directory_walk(void)
{
    rex_fs_dir *dir = NULL;
    rex_fs_meta meta;
    rex_fs_error err;
    char name[128];
    int has_entry = 0;
    unsigned count = 0U;

    rex_fs_error_clear(&err);
    CHECK(rex_fs_opendir(TEST_DIR, &dir, &err) == REX_OK);
    CHECK(dir != NULL);
    while (rex_fs_readdir(dir, name, sizeof(name), &meta, &has_entry, &err) == REX_OK
           && has_entry) {
        CHECK(name[0] != '\0');
        CHECK(meta.kind == REX_FS_KIND_FILE || meta.kind == REX_FS_KIND_DIRECTORY);
        ++count;
    }
    CHECK(count == 1U);
    rex_fs_close_dir(dir);
}

static void test_paths(void)
{
    char base[512];
    char resolved[512];
    char entry[512];
    rex_fs_error err;

    rex_fs_error_clear(&err);
    CHECK(rex_fs_realpath(".", base, sizeof(base), &err) == REX_OK);
    CHECK(rex_fs_resolve_absolute(base, resolved, sizeof(resolved), &err) == REX_OK);
    CHECK(rex_fs_name_equal(base, resolved));

    snprintf(entry, sizeof(entry), "%s/missing", base);
    CHECK(rex_fs_resolve_entry(entry, resolved, sizeof(resolved), &err) == REX_OK);
    CHECK(strlen(resolved) > strlen(base));

    CHECK(rex_fs_name_equal("MiXeD", "mixed"));
    CHECK(rex_fs_path_overlap("C:\\root", "C:\\root\\child"));
    CHECK(!rex_fs_path_overlap("C:\\root", "C:\\other"));
}

int main(void)
{
    cleanup();
    test_basic_io();
    test_unsupported();
    test_errors();
    test_directory_walk();
    test_paths();
    cleanup();
    if (failures != 0) {
        fprintf(stderr, "%d OS/2 filesystem test failure(s)\n", failures);
        return 1;
    }
    printf("os2 fs tests passed\n");
    return 0;
}
