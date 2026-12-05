#ifndef REX_TIME_TEST_H
#define REX_TIME_TEST_H

#include "rex/rex_time.h"

/* Deterministic clock control for the fake backend used by tests. */
void rex_time_test_set(rex_time now);
void rex_time_test_advance(rex_duration span);

#endif
