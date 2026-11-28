#ifndef REX_MUTEX_H
#define REX_MUTEX_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"

typedef struct rex_mutex rex_mutex;

rex_result rex_mutex_init(rex_mutex **out, rex_error *err);
void rex_mutex_destroy(rex_mutex *mutex);
rex_result rex_mutex_lock(rex_mutex *mutex);
rex_result rex_mutex_unlock(rex_mutex *mutex);

#endif
