#ifndef REX_STOP_H
#define REX_STOP_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"

/* Process-global graceful-stop state. Reset explicitly at process startup,
   then install handlers; installation and loop creation preserve the flag. */
rex_result rex_stop_install(rex_error *err);
void rex_stop_reset(void);
void rex_stop_request(void);
int rex_stop_requested(void);

#endif
