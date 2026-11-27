#include "rex/rex_log.h"
#include "rex/rex_port.h"

#include <string.h>

const char *rex_log_level_name(rex_log_level level)
{
    switch (level) {
    case REX_LOG_OFF:
        return "off";
    case REX_LOG_ERROR:
        return "error";
    case REX_LOG_WARN:
        return "warn";
    case REX_LOG_INFO:
        return "info";
    case REX_LOG_DEBUG:
        return "debug";
    }
    return "unknown";
}

rex_bool rex_log_level_parse(const char *name, rex_log_level *out)
{
    if (name == NULL || out == NULL)
        return REX_FALSE;
    if (strcmp(name, "off") == 0) {
        *out = REX_LOG_OFF;
        return REX_TRUE;
    }
    if (strcmp(name, "error") == 0) {
        *out = REX_LOG_ERROR;
        return REX_TRUE;
    }
    if (strcmp(name, "warn") == 0) {
        *out = REX_LOG_WARN;
        return REX_TRUE;
    }
    if (strcmp(name, "info") == 0) {
        *out = REX_LOG_INFO;
        return REX_TRUE;
    }
    if (strcmp(name, "debug") == 0) {
        *out = REX_LOG_DEBUG;
        return REX_TRUE;
    }
    return REX_FALSE;
}

void rex_log(struct rex_port *port, rex_log_level level, const char *message)
{
    if (port == NULL)
        return;
    rex_port_log(port, level, message);
}
