#ifndef REX_TRANSFER_TEST_H
#define REX_TRANSFER_TEST_H

#include "rex/rex_transfer.h"

#if defined(REX_PORT_TEST)
/* Fail the next encoding of this terminal kind, without changing its outcome. */
void rex_transfer_test_fail_terminal(rex_message_kind kind);
void rex_transfer_test_reset(void);
int rex_transfer_test_exclude_match(const char *pattern, const char *path);
int rex_transfer_test_exclude_pattern_valid(const char *pattern);
int rex_transfer_test_component_valid(const char *name);
int rex_transfer_test_reserved_name(const char *name);
#endif

#endif
