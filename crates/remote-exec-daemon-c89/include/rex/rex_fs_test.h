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

#endif
