#ifndef REX_FS_TEST_H
#define REX_FS_TEST_H

#include "rex/rex_fs.h"

#if defined(REX_PORT_TEST)
rex_fs_reason rex_fs_test_reason_from_native(rex_fs_native_domain domain, int native);
#endif

#endif
