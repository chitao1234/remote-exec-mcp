#ifndef REX_ENCODING_TEST_H
#define REX_ENCODING_TEST_H

#include "rex/rex_types.h"

#if defined(REX_OS2_ENCODING_TEST)
void rex_encoding_test_set_codepages(const unsigned long *codepages, unsigned count);
void rex_encoding_test_fail_query(int enabled);
void rex_encoding_test_fail_plan_alloc(int stage);
void rex_encoding_test_reset_plan(void);
unsigned long rex_encoding_test_primary_codepage(void);
unsigned rex_encoding_test_fallback_count(void);
unsigned long rex_encoding_test_fallback_codepage(unsigned index);
#endif

#endif
