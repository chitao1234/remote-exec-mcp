#ifndef REX_FS_TEST_H
#define REX_FS_TEST_H

#include "rex/rex_fs.h"

#if defined(REX_PORT_TEST)
/* Report a native close failure after closing the real directory handle. */
void rex_fs_test_fail_close_dir(int enabled);
rex_fs_reason rex_fs_test_reason_from_native(rex_fs_native_domain domain, int native);
#endif

#endif
