#include "rex/rex_config.h"
#include "rex/rex_text.h"
#include "rex/rex_config_test.h"
#include "rex/rex_buf.h"
#include "rex/rex_fs.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(REX_CONFIG_TEST)
static int config_test_read_failure;
static int config_test_close_failure;

void rex_config_test_force_io_failures(int read_failure, int close_failure)
{
    config_test_read_failure = read_failure;
    config_test_close_failure = close_failure;
}

static int config_file_error(FILE *file)
{
    if (config_test_read_failure) {
        config_test_read_failure = 0;
        return 1;
    }
    return ferror(file);
}

static int config_file_close(FILE *file)
{
    int result = fclose(file);

    if (config_test_close_failure) {
        config_test_close_failure = 0;
        return EOF;
    }
    return result;
}
#else
#define config_file_error(file) ferror(file)
#define config_file_close(file) fclose(file)
#endif

static char *rex_trim(char *text)
{
    char *start;
    char *end;

    start = text;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')
        ++start;
    end = start + strlen(start);
    while (end > start) {
        char ch = end[-1];
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n')
            break;
        --end;
    }
    *end = '\0';
    return start;
}

static rex_result validate_workdir(const rex_config *config, rex_error *err)
{
    rex_fs_meta metadata;
    rex_fs_error fs_error;
    int path_bytes;
    rex_size path_length;
    const char *path_suffix;
    rex_result result;
    rex_text message;

    if (config->workdir[0] == '\0')
        return REX_OK;
    result = rex_fs_stat(config->workdir, &metadata, &fs_error);
    if (result == REX_OK && metadata.kind == REX_FS_KIND_DIRECTORY)
        return REX_OK;
    if (err == NULL)
        return REX_ERR_INVALID;
    err->code = REX_ERR_INVALID;
    /* Leave room for the reason, native error code, ellipsis and terminator.
       Only the diagnostic path is shortened; filesystem checks use it whole. */
    path_bytes = (int)sizeof(err->message) - 64;
    path_length = strlen(config->workdir);
    path_suffix = path_length > (rex_size)path_bytes ? "..." : "";
    if (path_length > (rex_size)path_bytes)
        path_length = (rex_size)path_bytes;
    rex_text_init(&message, err->message, sizeof(err->message));
    if (result != REX_OK) {
        if (fs_error.reason == REX_FS_REASON_NOT_FOUND) {
            (void)rex_text_append(&message, "workdir '");
            (void)rex_text_append_n(&message, config->workdir, path_length);
            (void)rex_text_append(&message, path_suffix);
            (void)rex_text_append(&message, "' does not exist");
        } else {
            (void)rex_text_append(&message, "cannot access workdir '");
            (void)rex_text_append_n(&message, config->workdir, path_length);
            (void)rex_text_append(&message, path_suffix);
            (void)rex_text_append(&message, "' (filesystem error ");
            (void)rex_text_append_long(&message, (long)fs_error.native);
            (void)rex_text_append(&message, ")");
        }
    } else {
        (void)rex_text_append(&message, "workdir '");
        (void)rex_text_append_n(&message, config->workdir, path_length);
        (void)rex_text_append(&message, path_suffix);
        (void)rex_text_append(&message, "' is not a directory");
    }
    return REX_ERR_INVALID;
}

static void rex_strip_quotes(char *text)
{
    rex_size len;

    len = strlen(text);
    if (len < 2U)
        return;
    if ((text[0] == '"' && text[len - 1U] == '"') || (text[0] == '\'' && text[len - 1U] == '\'')) {
        memmove(text, text + 1, len - 2U);
        text[len - 2U] = '\0';
    }
}

static rex_bool rex_parse_u32(const char *text, rex_u32 *out)
{
    char *end;
    unsigned long value;

    if (text == NULL || out == NULL || *text == '\0')
        return REX_FALSE;
    if (*text == '-' || *text == '+')
        return REX_FALSE;
    errno = 0;
    value = strtoul(text, &end, 10);
    if (*end != '\0' || errno == ERANGE)
        return REX_FALSE;
#if ULONG_MAX > 0xFFFFFFFFUL
    if (value > 0xFFFFFFFFUL)
        return REX_FALSE;
#endif
    *out = (rex_u32)value;
    return REX_TRUE;
}

static rex_bool rex_parse_u64(const char *text, rex_u64 *out)
{
    rex_u64 value = 0U;
    const char *cursor;

    if (text == NULL || out == NULL || *text == '\0')
        return REX_FALSE;
    for (cursor = text; *cursor != '\0'; ++cursor) {
        rex_u64 digit;

        if (*cursor < '0' || *cursor > '9')
            return REX_FALSE;
        digit = (rex_u64)(*cursor - '0');
        if (value > (~(rex_u64)0U - digit) / 10U)
            return REX_FALSE;
        value = value * 10U + digit;
    }
    *out = value;
    return REX_TRUE;
}

static rex_bool rex_parse_bool(const char *text, rex_bool *out)
{
    if (strcmp(text, "true") == 0 || strcmp(text, "1") == 0) {
        *out = REX_TRUE;
        return REX_TRUE;
    }
    if (strcmp(text, "false") == 0 || strcmp(text, "0") == 0) {
        *out = REX_FALSE;
        return REX_TRUE;
    }
    return REX_FALSE;
}

static rex_bool rex_copy_string(char *dst, rex_size cap, const char *value)
{
    if (strlen(value) >= cap)
        return REX_FALSE;
    rex_strlcpy(dst, value, cap);
    return REX_TRUE;
}

static int uuid_hex_value(char ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

/* Accept the canonical 8-4-4-4-12 form and normalize it to lowercase. */
static rex_bool uuid_normalize(const char *text, rex_size length, char out[37])
{
    static const char digits[] = "0123456789abcdef";
    rex_size index;
    rex_size target = 0U;

    if (text == NULL || out == NULL || length != 36U)
        return REX_FALSE;
    for (index = 0U; index < length; ++index) {
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (text[index] != '-')
                return REX_FALSE;
            out[target++] = '-';
        } else {
            int value = uuid_hex_value(text[index]);

            if (value < 0)
                return REX_FALSE;
            out[target++] = digits[value];
        }
    }
    out[target] = '\0';
    return REX_TRUE;
}

static rex_bool broker_list_normalize(const char *value, char *out, rex_size capacity)
{
    const char *cursor = value;
    rex_size used = 0U;
    char normalized[37];

    if (value == NULL || out == NULL || capacity == 0U)
        return REX_FALSE;
    out[0] = '\0';
    while (*cursor != '\0') {
        const char *start;
        const char *end;

        while (*cursor == ' ' || *cursor == '\t' || *cursor == ',')
            ++cursor;
        if (*cursor == '\0')
            break;
        start = cursor;
        while (*cursor != '\0' && *cursor != ',')
            ++cursor;
        end = cursor;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
            --end;
        if (end == start)
            continue;
        if (!uuid_normalize(start, (rex_size)(end - start), normalized))
            return REX_FALSE;
        if (used != 0U) {
            if (used + 1U >= capacity)
                return REX_FALSE;
            out[used++] = ',';
        }
        if (used + 36U >= capacity)
            return REX_FALSE;
        memcpy(out + used, normalized, 36U);
        used += 36U;
        out[used] = '\0';
    }
    return REX_TRUE;
}

void rex_config_defaults(rex_config *config)
{
    if (config == NULL)
        return;
    memset(config, 0, sizeof(*config));
    rex_strlcpy(config->target, "c89-daemon", sizeof(config->target));
    config->reverse_route[0] = '\0';
    config->reverse_route_set = REX_FALSE;
    config->default_shell[0] = '\0';
    config->workdir[0] = '\0';
    config->expected_broker_id[0] = '\0';
    config->allowed_brokers[0] = '\0';
    config->allowed_brokers_set = REX_FALSE;
    rex_strlcpy(config->reverse_broker_host, "127.0.0.1", sizeof(config->reverse_broker_host));
    config->reverse_broker_port = 0U;
    config->listen_host[0] = '\0';
    config->listen_port = 0U;
    config->connection_mode = REX_CONNECTION_REVERSE;
    config->reverse_transport = REX_TRANSPORT_HTTP;
    config->reverse_allow_insecure_http = REX_FALSE;
    config->max_open_sessions = 8U;
    config->request_timeout_ms = 300000U;
    config->spawn_timeout_ms = 15000U;
    config->abandon_timeout_ms = 5000U;
    config->replay_window_bytes = 262144U;
    config->broker_disconnect_ttl_seconds = 3600U;
    config->liveness_interval_ms = 10000U;
    config->liveness_timeout_ms = 10000U;
    config->liveness_missed_pongs = 3U;
    config->transfer_max_archive_bytes = REX_U64_C(536870912);
    config->transfer_max_entry_bytes = REX_U64_C(536870912);
    config->transfer_max_entries = REX_U64_C(1000000);
    config->transfer_max_path_bytes = REX_U64_C(32768);
    config->max_envelope_bytes = 1048576U;
    config->allow_apply_patch = REX_TRUE;
    config->log_level = REX_LOG_INFO;
}

rex_result rex_config_load(rex_config *config, const char *path, rex_error *err)
{
    FILE *file;
    char line[512];
    char *eq;
    char *key;
    char *value;
    rex_result result;
    rex_u32 number;

    if (config == NULL || path == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid config arguments");
        return REX_ERR_INVALID;
    }
    rex_error_clear(err);
    file = fopen(path, "r");
    if (file == NULL) {
        rex_error_set(err, REX_ERR_IO, "cannot open config file");
        return REX_ERR_IO;
    }
    result = REX_OK;
    while (fgets(line, (int)sizeof(line), file) != NULL) {
        if (strchr(line, '\n') == NULL && !feof(file)) {
            int next = fgetc(file);

            if (next != '\n' && next != EOF) {
                rex_error_set(err, REX_ERR_INVALID, "config line is too long");
                result = REX_ERR_INVALID;
                break;
            }
        }
        eq = strchr(line, '=');
        if (eq == NULL)
            continue;
        *eq = '\0';
        key = rex_trim(line);
        value = rex_trim(eq + 1);
        if (*key == '\0' || *key == '#' || *key == ';')
            continue;
        rex_strip_quotes(value);

        if (strcmp(key, "target") == 0) {
            if (!rex_copy_string(config->target, sizeof(config->target), value)) {
                rex_error_set(err, REX_ERR_INVALID, "target is too long");
                result = REX_ERR_INVALID;
                break;
            }
        } else if (strcmp(key, "reverse_route") == 0) {
            if (!rex_copy_string(config->reverse_route, sizeof(config->reverse_route), value)) {
                rex_error_set(err, REX_ERR_INVALID, "reverse_route is too long");
                result = REX_ERR_INVALID;
                break;
            }
            config->reverse_route_set = REX_TRUE;
        } else if (strcmp(key, "daemon_id") == 0) {
            char normalized[37];

            if (!rex_copy_string(config->daemon_id, sizeof(config->daemon_id), value)) {
                rex_error_set(err, REX_ERR_INVALID, "daemon_id is too long");
                result = REX_ERR_INVALID;
                break;
            }
            if (!uuid_normalize(config->daemon_id, strlen(config->daemon_id), normalized)
                || strcmp(normalized, config->daemon_id) != 0) {
                rex_error_set(err, REX_ERR_INVALID, "daemon_id must be a lowercase UUID");
                result = REX_ERR_INVALID;
                break;
            }
        } else if (strcmp(key, "default_shell") == 0) {
            if (!rex_copy_string(config->default_shell, sizeof(config->default_shell), value)) {
                rex_error_set(err, REX_ERR_INVALID, "default_shell is too long");
                result = REX_ERR_INVALID;
                break;
            }
        } else if (strcmp(key, "workdir") == 0) {
            if (!rex_copy_string(config->workdir, sizeof(config->workdir), value)) {
                rex_error_set(err, REX_ERR_INVALID, "workdir is too long");
                result = REX_ERR_INVALID;
                break;
            }
        } else if (strcmp(key, "reverse_broker_host") == 0) {
            if (!rex_copy_string(
                    config->reverse_broker_host,
                    sizeof(config->reverse_broker_host),
                    value
                )) {
                rex_error_set(err, REX_ERR_INVALID, "reverse_broker_host is too long");
                result = REX_ERR_INVALID;
                break;
            }
        } else if (strcmp(key, "reverse_broker_port") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U || number > 65535U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid reverse_broker_port");
                result = REX_ERR_INVALID;
                break;
            }
            config->reverse_broker_port = (rex_u16)number;
        } else if (strcmp(key, "listen_host") == 0) {
            if (!rex_copy_string(config->listen_host, sizeof(config->listen_host), value)) {
                rex_error_set(err, REX_ERR_INVALID, "listen_host is too long");
                result = REX_ERR_INVALID;
                break;
            }
        } else if (strcmp(key, "listen_port") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U || number > 65535U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid listen_port");
                result = REX_ERR_INVALID;
                break;
            }
            config->listen_port = (rex_u16)number;
        } else if (strcmp(key, "connection_mode") == 0) {
            if (strcmp(value, "reverse") == 0) {
                config->connection_mode = REX_CONNECTION_REVERSE;
            } else if (strcmp(value, "direct") == 0) {
                config->connection_mode = REX_CONNECTION_DIRECT;
            } else {
                rex_error_set(
                    err,
                    REX_ERR_UNSUPPORTED,
                    "connection_mode must be reverse or direct"
                );
                result = REX_ERR_UNSUPPORTED;
                break;
            }
        } else if (strcmp(key, "reverse_transport") == 0) {
            if (strcmp(value, "http") != 0) {
                rex_error_set(err, REX_ERR_UNSUPPORTED, "only http reverse transport is supported");
                result = REX_ERR_UNSUPPORTED;
                break;
            }
            config->reverse_transport = REX_TRANSPORT_HTTP;
        } else if (strcmp(key, "reverse_allow_insecure_http") == 0) {
            if (!rex_parse_bool(value, &config->reverse_allow_insecure_http)) {
                rex_error_set(err, REX_ERR_INVALID, "invalid reverse_allow_insecure_http");
                result = REX_ERR_INVALID;
                break;
            }
        } else if (strcmp(key, "max_open_sessions") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid max_open_sessions");
                result = REX_ERR_INVALID;
                break;
            }
            config->max_open_sessions = number;
        } else if (strcmp(key, "request_timeout_ms") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid request_timeout_ms");
                result = REX_ERR_INVALID;
                break;
            }
            config->request_timeout_ms = number;
        } else if (strcmp(key, "spawn_timeout_ms") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid spawn_timeout_ms");
                result = REX_ERR_INVALID;
                break;
            }
            config->spawn_timeout_ms = number;
        } else if (strcmp(key, "abandon_timeout_ms") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid abandon_timeout_ms");
                result = REX_ERR_INVALID;
                break;
            }
            config->abandon_timeout_ms = number;
        } else if (strcmp(key, "replay_window_bytes") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid replay_window_bytes");
                result = REX_ERR_INVALID;
                break;
            }
            config->replay_window_bytes = number;
        } else if (strcmp(key, "broker_disconnect_ttl_seconds") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid broker_disconnect_ttl_seconds");
                result = REX_ERR_INVALID;
                break;
            }
            config->broker_disconnect_ttl_seconds = number;
        } else if (strcmp(key, "liveness_interval_ms") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid liveness_interval_ms");
                result = REX_ERR_INVALID;
                break;
            }
            config->liveness_interval_ms = number;
        } else if (strcmp(key, "liveness_timeout_ms") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid liveness_timeout_ms");
                result = REX_ERR_INVALID;
                break;
            }
            config->liveness_timeout_ms = number;
        } else if (strcmp(key, "liveness_missed_pongs") == 0) {
            if (!rex_parse_u32(value, &number) || number == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid liveness_missed_pongs");
                result = REX_ERR_INVALID;
                break;
            }
            config->liveness_missed_pongs = number;
        } else if (strcmp(key, "expected_broker_id") == 0) {
            char normalized[37];

            if (strlen(value) >= sizeof(config->expected_broker_id)) {
                rex_error_set(err, REX_ERR_INVALID, "expected_broker_id is too long");
                result = REX_ERR_INVALID;
                break;
            }
            if (!uuid_normalize(value, strlen(value), normalized)) {
                rex_error_set(err, REX_ERR_INVALID, "expected_broker_id must be a UUID");
                result = REX_ERR_INVALID;
                break;
            }
            rex_strlcpy(config->expected_broker_id, normalized, sizeof(config->expected_broker_id));
        } else if (strcmp(key, "allowed_brokers") == 0) {
            char normalized[sizeof(config->allowed_brokers)];

            config->allowed_brokers_set = REX_TRUE;
            if (strlen(value) >= sizeof(config->allowed_brokers)) {
                rex_error_set(err, REX_ERR_INVALID, "allowed_brokers is too long");
                result = REX_ERR_INVALID;
                break;
            }
            if (!broker_list_normalize(value, normalized, sizeof(normalized))) {
                rex_error_set(err, REX_ERR_INVALID, "allowed_brokers entries must be UUIDs");
                result = REX_ERR_INVALID;
                break;
            }
            rex_strlcpy(config->allowed_brokers, normalized, sizeof(config->allowed_brokers));
        } else if (strcmp(key, "transfer_max_archive_bytes") == 0) {
            rex_u64 number64;

            if (!rex_parse_u64(value, &number64) || number64 == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid transfer_max_archive_bytes");
                result = REX_ERR_INVALID;
                break;
            }
            config->transfer_max_archive_bytes = number64;
        } else if (strcmp(key, "transfer_max_entry_bytes") == 0) {
            rex_u64 number64;

            if (!rex_parse_u64(value, &number64) || number64 == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid transfer_max_entry_bytes");
                result = REX_ERR_INVALID;
                break;
            }
            config->transfer_max_entry_bytes = number64;
        } else if (strcmp(key, "transfer_max_entries") == 0) {
            rex_u64 number64;

            if (!rex_parse_u64(value, &number64) || number64 == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid transfer_max_entries");
                result = REX_ERR_INVALID;
                break;
            }
            config->transfer_max_entries = number64;
        } else if (strcmp(key, "transfer_max_path_bytes") == 0) {
            rex_u64 number64;

            if (!rex_parse_u64(value, &number64) || number64 == 0U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid transfer_max_path_bytes");
                result = REX_ERR_INVALID;
                break;
            }
            config->transfer_max_path_bytes = number64;
        } else if (strcmp(key, "max_envelope_bytes") == 0) {
            if (!rex_parse_u32(value, &number) || number < 4096U) {
                rex_error_set(err, REX_ERR_INVALID, "invalid max_envelope_bytes");
                result = REX_ERR_INVALID;
                break;
            }
            config->max_envelope_bytes = number;
        } else if (strcmp(key, "allow_apply_patch") == 0) {
            if (!rex_parse_bool(value, &config->allow_apply_patch)) {
                rex_error_set(err, REX_ERR_INVALID, "invalid allow_apply_patch");
                result = REX_ERR_INVALID;
                break;
            }
        } else if (strcmp(key, "log_level") == 0) {
            if (!rex_log_level_parse(value, &config->log_level)) {
                rex_error_set(err, REX_ERR_INVALID, "invalid log_level");
                result = REX_ERR_INVALID;
                break;
            }
        }
    }
    if (result == REX_OK && config_file_error(file)) {
        rex_log_line log;

        rex_log_begin(&log, REX_LOG_ERROR, "config", "read failed");
        rex_log_str(&log, "path", path);
        rex_log_errno(&log, errno);
        rex_log_flush(&log);
        rex_error_set(err, REX_ERR_IO, "config read failed");
        result = REX_ERR_IO;
    }
    if (config_file_close(file) != 0) {
        rex_log_line log;

        rex_log_begin(
            &log,
            result == REX_OK ? REX_LOG_ERROR : REX_LOG_WARN,
            "config",
            "close failed"
        );
        rex_log_str(&log, "path", path);
        rex_log_errno(&log, errno);
        rex_log_flush(&log);
        if (result == REX_OK) {
            rex_error_set(err, REX_ERR_IO, "config close failed");
            result = REX_ERR_IO;
        }
    }
    if (result != REX_OK)
        return result;
    if (!config->reverse_route_set)
        rex_strlcpy(config->reverse_route, config->target, sizeof(config->reverse_route));
    if (config->reverse_route_set && config->reverse_route[0] == '\0') {
        rex_error_set(err, REX_ERR_INVALID, "reverse_route must not be empty");
        return REX_ERR_INVALID;
    }
    if (config->max_open_sessions == 0U || config->request_timeout_ms == 0U
        || config->spawn_timeout_ms == 0U || config->abandon_timeout_ms == 0U
        || config->replay_window_bytes == 0U || config->broker_disconnect_ttl_seconds == 0U
        || config->liveness_interval_ms == 0U || config->liveness_timeout_ms == 0U
        || config->liveness_missed_pongs == 0U || config->transfer_max_archive_bytes == 0U
        || config->transfer_max_entry_bytes == 0U || config->transfer_max_entries == 0U
        || config->transfer_max_path_bytes == 0U
        || config->transfer_max_entry_bytes > config->transfer_max_archive_bytes
        || config->max_envelope_bytes < 4096U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid config limits");
        return REX_ERR_INVALID;
    }
    return validate_workdir(config, err);
}
