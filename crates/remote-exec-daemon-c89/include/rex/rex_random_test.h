#ifndef REX_RANDOM_TEST_H
#define REX_RANDOM_TEST_H

#include "rex/rex_platform.h"

#if defined(REX_PORT_TEST) && (defined(REX_PLATFORM_POSIX) || defined(REX_PLATFORM_OS2))
void rex_random_test_fail(int enabled);
#endif

#endif
