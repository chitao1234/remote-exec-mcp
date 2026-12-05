#ifndef REX_LOG_H
#define REX_LOG_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"

typedef enum {
    REX_LOG_OFF = 0,
    REX_LOG_ERROR,
    REX_LOG_WARN,
    REX_LOG_INFO,
    REX_LOG_DEBUG,
    REX_LOG_TRACE
} rex_log_level;

typedef struct {
    char data[1024];
    rex_size len;
    rex_log_level level;
    const char *component;
    const char *message;
    int failed;
} rex_log_line;

const char *rex_log_level_name(rex_log_level level);
rex_bool rex_log_level_parse(const char *name, rex_log_level *out);
void rex_log_set_level(rex_log_level level);
rex_log_level rex_log_get_level(void);

void rex_log_begin(
    rex_log_line *line,
    rex_log_level level,
    const char *component,
    const char *message
);
void rex_log_str(rex_log_line *line, const char *name, const char *value);
void rex_log_uint(rex_log_line *line, const char *name, unsigned long value);
void rex_log_int(rex_log_line *line, const char *name, long value);
void rex_log_result(rex_log_line *line, rex_result result);
void rex_log_errno(rex_log_line *line, int error);
void rex_log_apiret(rex_log_line *line, unsigned long rc);
void rex_log_flush(rex_log_line *line);

/* Log a fatal contract violation at ERROR. Production code does not abort. */
void rex_log_fatal_error(const char *component, const char *message);

#endif
