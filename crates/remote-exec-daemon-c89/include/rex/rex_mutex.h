#ifndef REX_MUTEX_H
#define REX_MUTEX_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"

typedef struct rex_mutex rex_mutex;
typedef struct rex_condition rex_condition;

rex_result rex_mutex_init(rex_mutex **out, rex_error *err);
void rex_mutex_destroy(rex_mutex *mutex);
rex_result rex_mutex_lock(rex_mutex *mutex);
rex_result rex_mutex_unlock(rex_mutex *mutex);

rex_result rex_condition_init(rex_condition **out, rex_error *err);
void rex_condition_destroy(rex_condition *condition);
/* One waiter checks its predicate with locked_mutex held. Wait releases that
   mutex while blocked and returns with it held again; the caller rechecks
   the predicate after every wake. Signal while holding the same mutex. */
rex_result rex_condition_wait(rex_condition *condition, rex_mutex *locked_mutex,
    rex_u32 timeout_ms);
rex_result rex_condition_signal(rex_condition *condition);

#endif
