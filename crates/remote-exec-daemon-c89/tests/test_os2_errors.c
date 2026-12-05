/*
 * OS/2 error mapping tests: filesystem reasons and network argument errors.
 */

#include <stdio.h>
#include <string.h>

#include "rex/rex_fs.h"
#include "rex/rex_net.h"
#include "rex/rex_platform.h"

static int failures;
static int stop_flag;

/* The net adapter links without the port; stop is not exercised here. */
int rex_stop_requested(void)
{
    return stop_flag;
}

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

#define TEST_DIR "os2-err-test"
#define TEST_FILE TEST_DIR "\\file.txt"
#define TEST_MISSING TEST_DIR "\\missing"

static void cleanup(void)
{
    rex_fs_error err;

    rex_fs_error_clear(&err);
    (void)rex_fs_unlink(TEST_FILE, &err);
    (void)rex_fs_rmdir(TEST_DIR, &err);
}

static void test_fs_reasons(void)
{
    rex_fs_error err;
    rex_fs_meta meta;
    rex_fs_file *file = NULL;
    rex_fs_dir *dir = NULL;
    char target[32];

    rex_fs_error_clear(&err);
    CHECK(err.reason == REX_FS_REASON_NONE);
    CHECK(err.domain == REX_FS_NATIVE_NONE);
    CHECK(err.native == 0);

    CHECK(rex_fs_mkdir(TEST_DIR, 0755U, &err) == REX_OK);
    CHECK(rex_fs_mkdir(TEST_DIR, 0755U, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_EXISTS);
    CHECK(err.domain == REX_FS_NATIVE_OS2 && err.native != 0);

    CHECK(rex_fs_open_write(TEST_FILE, &file, &err) == REX_OK);
    CHECK(rex_fs_close_file(file, &err) == REX_OK);

    CHECK(rex_fs_stat(TEST_MISSING, &meta, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_NOT_FOUND);
    CHECK(err.domain == REX_FS_NATIVE_OS2 && err.native != 0);

    CHECK(rex_fs_unlink(TEST_MISSING, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_NOT_FOUND);

    CHECK(rex_fs_rmdir(TEST_DIR, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_OTHER);

    CHECK(rex_fs_opendir(TEST_FILE, &dir, &err) == REX_ERR_IO);
    CHECK(err.reason == REX_FS_REASON_NOT_DIRECTORY);
    if (dir != NULL)
        rex_fs_close_dir(dir);

    CHECK(rex_fs_symlink("file.txt", TEST_DIR "\\link", &err) == REX_ERR_UNSUPPORTED);
    CHECK(err.reason == REX_FS_REASON_UNSUPPORTED);
    CHECK(err.domain == REX_FS_NATIVE_NONE);
    CHECK(rex_fs_readlink(TEST_DIR "\\link", target, sizeof(target), &err) == REX_ERR_UNSUPPORTED);
    CHECK(err.reason == REX_FS_REASON_UNSUPPORTED);
}

static void test_net_errors(void)
{
    rex_error err;
    rex_net *net = NULL;
    rex_u16 port = 0U;
    rex_u8 byte = 0U;
    rex_size got = 0U;

    rex_error_clear(&err);
    rex_net_close(NULL);
    CHECK(rex_net_connect("not-an-ip", 1U, 10U, &net, &err) == REX_ERR_INVALID);
    CHECK(net == NULL);
    CHECK(rex_net_listen("not-an-ip", 0U, &net, &port, &err) == REX_ERR_INVALID);
    CHECK(rex_net_accept(NULL, 10U, &net, &err) == REX_ERR_INVALID);
    CHECK(rex_net_recv(NULL, &byte, 1U, &got, 10U, &err) == REX_ERR_INVALID);
    CHECK(rex_net_send_all(NULL, "x", 1U, &err) == REX_ERR_INVALID);
    CHECK(rex_net_wait_writable(NULL, 10U, &err) == REX_ERR_INVALID);
    CHECK(rex_net_set_nonblocking(NULL, &err) == REX_ERR_INVALID);
}

int main(void)
{
    cleanup();
    test_fs_reasons();
    test_net_errors();
    cleanup();
    if (failures != 0) {
        fprintf(stderr, "%d OS/2 error test failure(s)\n", failures);
        return 1;
    }
    printf("os2 error tests passed\n");
    return 0;
}
