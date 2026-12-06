#ifndef REX_CONFIG_TEST_H
#define REX_CONFIG_TEST_H

#include "rex/rex_config.h"

#if defined(REX_CONFIG_TEST)
void rex_config_test_force_io_failures(int read_failure, int close_failure);
#endif

#endif
