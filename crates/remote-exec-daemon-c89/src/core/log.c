#include "rex/rex_log.h"

#include "rex/rex_buf.h"
#include "rex/rex_text.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "rex/rex_platform.h"

#if defined(REX_PLATFORM_OS2)
#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>
#else
#include <sys/time.h>
#endif

static rex_log_level rex_log_current_level = REX_LOG_INFO;

void rex_log_set_level(rex_log_level level)
{
    rex_log_current_level = level;
}

rex_log_level rex_log_get_level(void)
{
    return rex_log_current_level;
}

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
    case REX_LOG_TRACE:
        return "trace";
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
    if (strcmp(name, "trace") == 0) {
        *out = REX_LOG_TRACE;
        return REX_TRUE;
    }
    return REX_FALSE;
}

static void log_append(rex_log_line *line, const char *text, rex_size length)
{
    if (line == NULL || text == NULL || line->failed)
        return;
    if (length >= sizeof(line->data) - line->len) {
        line->failed = 1;
        return;
    }
    memcpy(line->data + line->len, text, length);
    line->len += length;
    line->data[line->len] = '\0';
}

static void log_field_prefix(rex_log_line *line, const char *name)
{
    log_append(line, " ", 1U);
    log_append(line, name, strlen(name));
    log_append(line, "=", 1U);
}

void rex_log_begin(
    rex_log_line *line,
    rex_log_level level,
    const char *component,
    const char *message
)
{
    if (line == NULL)
        return;
    memset(line, 0, sizeof(*line));
    line->level = level;
    line->component = component;
    line->message = message;
}

void rex_log_str(rex_log_line *line, const char *name, const char *value)
{
    if (line == NULL || name == NULL || value == NULL)
        return;
    log_field_prefix(line, name);
    log_append(line, "`", 1U);
    log_append(line, value, strlen(value));
    log_append(line, "`", 1U);
}

void rex_log_uint(rex_log_line *line, const char *name, unsigned long value)
{
    char number[32];
    rex_text text;

    if (line == NULL || name == NULL)
        return;
    rex_text_init(&text, number, sizeof(number));
    if (!rex_text_append_ulong(&text, value))
        return;
    log_field_prefix(line, name);
    log_append(line, number, text.length);
}

void rex_log_int(rex_log_line *line, const char *name, long value)
{
    char number[32];
    rex_text text;

    if (line == NULL || name == NULL)
        return;
    rex_text_init(&text, number, sizeof(number));
    if (!rex_text_append_long(&text, value))
        return;
    log_field_prefix(line, name);
    log_append(line, number, text.length);
}

void rex_log_result(rex_log_line *line, rex_result result)
{
    rex_log_str(line, "result", rex_result_name(result));
}

void rex_log_errno(rex_log_line *line, int error)
{
    rex_log_int(line, "errno", (long)error);
}

void rex_log_apiret(rex_log_line *line, unsigned long rc)
{
    rex_log_uint(line, "apiret", rc);
}

static void log_timestamp(char *out, rex_size capacity)
{
#if defined(REX_PLATFORM_OS2)
    DATETIME now;
    memset(&now, 0, sizeof(now));
    if (DosGetDateTime(&now) != NO_ERROR) {
        snprintf(out, capacity, "0000-00-00 00:00:00.000");
        return;
    }
    snprintf(
        out,
        capacity,
        "%04u-%02u-%02u %02u:%02u:%02u.%03u",
        (unsigned)now.year,
        (unsigned)now.month,
        (unsigned)now.day,
        (unsigned)now.hours,
        (unsigned)now.minutes,
        (unsigned)now.seconds,
        (unsigned)now.hundredths * 10U
    );
#else
    struct timeval tv;
    struct tm value;
    memset(&tv, 0, sizeof(tv));
    memset(&value, 0, sizeof(value));
    if (gettimeofday(&tv, NULL) != 0 || localtime_r(&tv.tv_sec, &value) == NULL) {
        snprintf(out, capacity, "0000-00-00 00:00:00.000");
        return;
    }
    snprintf(
        out,
        capacity,
        "%04d-%02d-%02d %02d:%02d:%02d.%03d",
        value.tm_year + 1900,
        value.tm_mon + 1,
        value.tm_mday,
        value.tm_hour,
        value.tm_min,
        value.tm_sec,
        (int)(tv.tv_usec / 1000)
    );
#endif
}

void rex_log_flush(rex_log_line *line)
{
    char timestamp[40];
    char level[8];
    char output[1200];
    const char *component;
    const char *message;
    const char *fields;
    rex_size level_length;

    if (line == NULL || line->level == REX_LOG_OFF || line->level > rex_log_current_level)
        return;
    component = (line->component != NULL) ? line->component : "daemon";
    message = (line->message != NULL) ? line->message : "";
    fields = (line->len != 0U) ? line->data : "";
    log_timestamp(timestamp, sizeof(timestamp));
    level_length = rex_strlcpy(level, rex_log_level_name(line->level), sizeof(level));
    {
        int index;
        for (index = 0; (rex_size)index < level_length && index < (int)sizeof(level) - 1; ++index) {
            if (level[index] >= 'a' && level[index] <= 'z')
                level[index] = (char)(level[index] - 'a' + 'A');
        }
    }
    snprintf(
        output,
        sizeof(output),
        "%s %-5s %s %s%s",
        timestamp,
        level,
        component,
        message,
        fields
    );
    fprintf(stderr, "%s\n", output);
    fflush(stderr);
}

void rex_log_fatal_error(const char *component, const char *message)
{
    rex_log_line line;

    /* A contract violation must stay visible regardless of log filtering. */
    rex_log_set_level(REX_LOG_ERROR);
    rex_log_begin(&line, REX_LOG_ERROR, component, message);
    rex_log_flush(&line);
}
