#ifndef REX_FS_TEST_H
#define REX_FS_TEST_H

#include "rex/rex_fs.h"
#include "rex/rex_platform.h"

#if defined(REX_PORT_TEST)
/* Report a native close failure after closing the real directory handle. */
void rex_fs_test_fail_close_dir(int enabled);
rex_fs_reason rex_fs_test_reason_from_native(rex_fs_native_domain domain, int native);
#if defined(REX_PLATFORM_OS2)
void rex_fs_test_fail_opendir_alloc(int stage);
void rex_fs_test_fail_readdir(int stage, int native);
#define REX_FS_TEST_READDIR_FIRST 1
#define REX_FS_TEST_READDIR_NEXT 2
#endif
#endif

#if defined(REX_TRANSFER_TEST)
/* Arm only around the transfer operation; fixture I/O uses the real adapter.
   Close still consumes its handle. Short writes reach the real file before
   the next write reports ENOSPC. All faults are one-shot. */
void rex_fs_test_transfer_reset(void);
void rex_fs_test_fail_next_read(void);
void rex_fs_test_fail_next_close_file(void);
void rex_fs_test_write_prefix_then_fail(rex_size prefix);
void rex_fs_test_fail_unlink_after(unsigned successful);
unsigned rex_fs_test_read_calls(void);
unsigned rex_fs_test_close_file_calls(void);
#endif

#endif
