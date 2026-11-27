#ifndef REX_LOG_H
#define REX_LOG_H

#include "rex/rex_types.h"

typedef enum {
    REX_LOG_OFF = 0,
    REX_LOG_ERROR,
    REX_LOG_WARN,
    REX_LOG_INFO,
    REX_LOG_DEBUG
} rex_log_level;

struct rex_port;

const char *rex_log_level_name(rex_log_level level);
rex_bool rex_log_level_parse(const char *name, rex_log_level *out);
void rex_log(struct rex_port *port, rex_log_level level, const char *message);

#endif
