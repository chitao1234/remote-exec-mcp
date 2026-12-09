#include "rex/rex_platform.h"

#include <errno.h>
#include <io.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_spawn.h"
#include "rex/rex_stop.h"
#include "rex/rex_text.h"
#include "helper_os2_internal.h"
#include "native_os2_internal.h"

/* This entry runs in the helper process. It owns the inherited request and
   status handles and keeps the shell as its child until exit. No daemon
   process/worker state crosses this boundary. */

typedef enum {
    EXACT_IO_OK = 0,
    EXACT_IO_FAILED,
    EXACT_IO_INTERRUPTED
} exact_io_result;

#if defined(REX_OS2_TEST)
static int test_fail_api;
static int test_interrupt_api;
static unsigned test_interrupt_count;

void rex_os2_helper_test_fail_api(int which)
{
    test_fail_api = which;
}

void rex_os2_helper_test_interrupt_api(int which)
{
    test_interrupt_api = which;
}

unsigned rex_os2_helper_test_interrupt_count(void)
{
    return test_interrupt_count;
}
#endif

/* DosSetCurrentDir rejects a trailing separator; keep drive roots intact. */
static void normalize_workdir(char *path)
{
    size_t length = strlen(path);

    while (length > 1U) {
        char last = path[length - 1U];
        if (last != '\\' && last != '/')
            break;
        if (length == 3U && path[1] == ':')
            break;
        path[--length] = '\0';
    }
}

static int env_entry_filtered(const char *entry)
{
    return strnicmp(entry, "LANG=", 5U) == 0 || strnicmp(entry, "LC_", 3U) == 0;
}

/* Children get a POSIX-style UTF-8 locale; inherited LC_* would override it. */
static char *build_child_environment(PPIB pib)
{
    static const char overrides[] = "LANG=C.UTF-8\0"
                                    "LC_CTYPE=C.UTF-8\0"
                                    "LC_ALL=C.UTF-8";
    char *source;
    char *cursor;
    char *result;
    char *target;
    rex_size retained = 0U;
    rex_size total;

    if (pib == NULL || pib->pib_pchenv == NULL)
        return NULL;
    source = (char *)pib->pib_pchenv;
    cursor = source;
    while (*cursor != '\0') {
        rex_size length = strlen(cursor);
        if (!env_entry_filtered(cursor))
            retained += length + 1U;
        cursor += length + 1U;
    }
    total = retained + sizeof(overrides) + 1U;
    result = (char *)malloc(total);
    if (result == NULL)
        return NULL;
    target = result;
    cursor = source;
    while (*cursor != '\0') {
        rex_size length = strlen(cursor);
        if (!env_entry_filtered(cursor)) {
            memcpy(target, cursor, length + 1U);
            target += length + 1U;
        }
        cursor += length + 1U;
    }
    memcpy(target, overrides, sizeof(overrides));
    target += sizeof(overrides);
    *target = '\0';
    return result;
}

static exact_io_result read_exact(HFILE handle, void *data, ULONG len)
{
    char *bytes = (char *)data;
    ULONG offset = 0U;

    while (offset < len) {
        ULONG got = 0U;
        APIRET rc;

        if (rex_stop_requested())
            return EXACT_IO_INTERRUPTED;
#if defined(REX_OS2_TEST)
        if (test_fail_api == REX_OS2_TEST_FAIL_READ)
            return EXACT_IO_FAILED;
#endif
        for (;;) {
            if (rex_stop_requested())
                return EXACT_IO_INTERRUPTED;
#if defined(REX_OS2_TEST)
            if (test_interrupt_api == REX_OS2_TEST_INTERRUPT_READ
                || test_interrupt_api == REX_OS2_TEST_INTERRUPT_STOP_READ) {
                int request_stop = test_interrupt_api == REX_OS2_TEST_INTERRUPT_STOP_READ;

                test_interrupt_api = REX_OS2_TEST_INTERRUPT_NONE;
                ++test_interrupt_count;
                if (request_stop)
                    rex_stop_request();
                rc = ERROR_INTERRUPT;
            } else
#endif
                rc = DosRead(handle, bytes + offset, len - offset, &got);
            if (rc != ERROR_INTERRUPT)
                break;
            if (rex_stop_requested())
                return EXACT_IO_INTERRUPTED;
        }
        if (rex_stop_requested())
            return EXACT_IO_INTERRUPTED;
        if (rc != NO_ERROR || got == 0U)
            return EXACT_IO_FAILED;
        offset += got;
    }
    return EXACT_IO_OK;
}

static rex_bool text_equal_ci(const char *left, const char *right)
{
    while (*left != '\0' && *right != '\0') {
        char a = *left;
        char b = *right;
        if (a >= 'A' && a <= 'Z')
            a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = (char)(b - 'A' + 'a');
        if (a != b)
            return REX_FALSE;
        ++left;
        ++right;
    }
    return *left == '\0' && *right == '\0';
}

static rex_bool shell_is_cmd(const char *shell)
{
    const char *base = shell;
    const char *cursor;

    for (cursor = shell; *cursor != '\0'; ++cursor) {
        if (*cursor == '\\' || *cursor == '/' || *cursor == ':')
            base = cursor + 1;
    }
    return text_equal_ci(base, "cmd") || text_equal_ci(base, "cmd.exe")
           || text_equal_ci(base, "cmd32") || text_equal_ci(base, "cmd32.exe")
           || text_equal_ci(base, "4os2") || text_equal_ci(base, "4os2.exe");
}

static void helper_failure(HFILE status, const char *message)
{
    char buffer[256];
    ULONG written = 0U;
    rex_text text;

    rex_text_init(&text, buffer, sizeof(buffer));
    (void)rex_text_append_char(&text, 'E');
    {
        rex_size available = sizeof(buffer) - text.length - 1U;
        rex_size length = strlen(message);
        if (length > available)
            length = available;
        (void)rex_text_append_n(&text, message, length);
    }
    {
        APIRET rc = DosWrite(status, buffer, (ULONG)text.length, &written);
        if (rc != NO_ERROR || written != (ULONG)text.length)
            rex_os2_log_failure(__FILE__, __LINE__, "DosWrite", rc, written);
    }
}

/* OS/2 CRT argument quoting: double quotes group, \" is a literal quote. */
static size_t quoted_argument_size(const char *text)
{
    size_t size = 2U;
    size_t backslashes = 0U;

    for (; *text != '\0'; ++text) {
        if (*text == '\\') {
            ++backslashes;
            continue;
        }
        if (*text == '"')
            size += backslashes * 2U + 2U;
        else
            size += backslashes + 1U;
        backslashes = 0U;
    }
    return size + backslashes * 2U;
}

static char *write_quoted_argument(char *out, const char *text)
{
    size_t backslashes = 0U;

    *out++ = '"';
    for (; *text != '\0'; ++text) {
        if (*text == '\\') {
            ++backslashes;
            continue;
        }
        if (*text == '"') {
            while (backslashes > 0U) {
                *out++ = '\\';
                *out++ = '\\';
                --backslashes;
            }
            *out++ = '\\';
            *out++ = '"';
        } else {
            while (backslashes > 0U) {
                *out++ = '\\';
                --backslashes;
            }
            *out++ = *text;
        }
    }
    while (backslashes > 0U) {
        *out++ = '\\';
        *out++ = '\\';
        --backslashes;
    }
    *out++ = '"';
    return out;
}

static char *build_child_command(const char *shell, int cmd_shell, int login, const char *command)
{
    const char *prefix[2];
    int prefix_count = 0;
    int index;
    size_t shell_len = strlen(shell);
    size_t command_size;
    size_t length;
    char *buffer;
    char *cursor;

    if (cmd_shell) {
        prefix[prefix_count++] = "/c";
        command_size = strlen(command);
    } else {
        if (login)
            prefix[prefix_count++] = "-l";
        prefix[prefix_count++] = "-c";
        /* sh -c receives exactly one argument, so quote the command. */
        command_size = quoted_argument_size(command);
    }

    length = shell_len + 1U + 2U + 1U + command_size;
    for (index = 0; index < prefix_count; ++index) {
        length += strlen(prefix[index]);
        if (index != 0)
            ++length;
    }
    buffer = (char *)malloc(length);
    if (buffer == NULL)
        return NULL;
    memcpy(buffer, shell, shell_len + 1U);
    cursor = buffer + shell_len + 1U;
    for (index = 0; index < prefix_count; ++index) {
        size_t part = strlen(prefix[index]);
        if (index != 0)
            *cursor++ = ' ';
        memcpy(cursor, prefix[index], part);
        cursor += part;
    }
    *cursor++ = ' ';
    if (cmd_shell) {
        memcpy(cursor, command, command_size);
        cursor += command_size;
    } else {
        cursor = write_quoted_argument(cursor, command);
    }
    *cursor++ = '\0';
    *cursor = '\0';
    return buffer;
}

int rex_spawn_helper(int argc, char **argv)
{
    rex_helper_request request;
    HFILE request_read = REX_OS2_NO_HANDLE;
    HFILE stdin_read = REX_OS2_NO_HANDLE;
    HFILE output_write = REX_OS2_NO_HANDLE;
    HFILE status_write = REX_OS2_NO_HANDLE;
    char *payload = NULL;
    char *workdir;
    char *shell;
    char *command;
    char *child_command = NULL;
    int child_pid = -1;
    int child_status = 0;
    int exit_code = 1;
    RESULTCODES child_codes;
    PTIB tib;
    PPIB pib;
    char *child_env = NULL;
    APIRET rc;
    rex_error error;

    if (argc != 6)
        return 1;
    request_read = (HFILE)atoi(argv[2]);
    stdin_read = (HFILE)atoi(argv[3]);
    output_write = (HFILE)atoi(argv[4]);
    status_write = (HFILE)atoi(argv[5]);
    if (read_exact(request_read, &request, (ULONG)sizeof(request)) != EXACT_IO_OK) {
        helper_failure(status_write, "cannot read spawn request");
        return 127;
    }
    if (request.workdir_len > REX_OS2_MAX_REQUEST || request.shell_len > REX_OS2_MAX_REQUEST
        || request.command_len > REX_OS2_MAX_REQUEST
        || request.workdir_len + request.shell_len + request.command_len > REX_OS2_MAX_REQUEST) {
        helper_failure(status_write, "spawn request is too large");
        return 127;
    }
    payload = (char *)malloc((rex_size)(request.workdir_len + request.shell_len
                                        + request.command_len + 3U));
    if (payload == NULL) {
        helper_failure(status_write, "spawn request allocation failed");
        return 127;
    }
    if (request.workdir_len != 0U
        && read_exact(request_read, payload, request.workdir_len) != EXACT_IO_OK) {
        helper_failure(status_write, "cannot read workdir");
        return 127;
    }
    workdir = payload;
    workdir[request.workdir_len] = '\0';
    shell = payload + request.workdir_len + 1U;
    if (request.shell_len != 0U
        && read_exact(request_read, shell, request.shell_len) != EXACT_IO_OK) {
        helper_failure(status_write, "cannot read shell");
        return 127;
    }
    shell[request.shell_len] = '\0';
    command = shell + request.shell_len + 1U;
    if (request.command_len != 0U
        && read_exact(request_read, command, request.command_len) != EXACT_IO_OK) {
        helper_failure(status_write, "cannot read command");
        return 127;
    }
    command[request.command_len] = '\0';
    rex_os2_close_handle(&request_read);

    if (dup2(stdin_read, 0) < 0 || dup2(output_write, 1) < 0 || dup2(output_write, 2) < 0) {
        helper_failure(status_write, "cannot redirect standard handles");
        return 127;
    }
    if (stdin_read != REX_OS2_NO_HANDLE && stdin_read > 2)
        rex_os2_close_handle(&stdin_read);
    if (output_write != REX_OS2_NO_HANDLE && output_write > 2)
        rex_os2_close_handle(&output_write);
    if (rex_os2_set_inheritable(0, REX_TRUE, &error) != REX_OK
        || rex_os2_set_inheritable(1, REX_TRUE, &error) != REX_OK
        || rex_os2_set_inheritable(2, REX_TRUE, &error) != REX_OK) {
        free(payload);
        helper_failure(status_write, error.message);
        return 127;
    }

    if (workdir[0] != '\0') {
        char message[160];
        normalize_workdir(workdir);
        rc = DosSetCurrentDir(workdir);
        if (rc != NO_ERROR) {
            rex_text text;
            rex_size path_length;
            rex_size available;
            rex_text_init(&text, message, sizeof(message));
            (void)rex_text_append(&text, "cannot change working directory to ");
            available = sizeof(message) - text.length - 1U;
            path_length = strlen(workdir);
            if (path_length > available)
                path_length = available;
            (void)rex_text_append_n(&text, workdir, path_length);
            (void)rex_text_append(&text, " (error ");
            (void)rex_text_append_ulong(&text, (unsigned long)rc);
            (void)rex_text_append(&text, ")");
            helper_failure(status_write, message);
            return 126;
        }
    }
    if (shell[0] == '\0')
        shell = (char *)"cmd.exe";

    child_command = build_child_command(
        shell,
        shell_is_cmd(shell),
        (request.flags & REX_HELPER_LOGIN) != 0U,
        command
    );
    if (child_command == NULL) {
        free(payload);
        helper_failure(status_write, "child command allocation failed");
        return 127;
    }

    /*
     * OpenWatcom implements exec* on OS/2 as spawn + exit, which would
     * orphan the shell from the daemon. Keep the helper as the shell's
     * parent instead: signal readiness, wait, and forward its exit code.
     * Call DosExecPgm directly so the shell definitely inherits the pipe
     * handles rather than opening a new session.
     */
    if (rex_os2_set_inheritable(status_write, REX_FALSE, &error) != REX_OK) {
        free(child_command);
        free(payload);
        helper_failure(status_write, error.message);
        return 127;
    }
    memset(&child_codes, 0, sizeof(child_codes));
    rc = DosGetInfoBlocks(&tib, &pib);
    if (rc == NO_ERROR)
        child_env = build_child_environment(pib);
#if defined(REX_OS2_TEST)
    if (test_fail_api == REX_OS2_TEST_FAIL_EXEC_PGM)
        rc = ERROR_NOT_ENOUGH_MEMORY;
    else
#endif
        rc = DosExecPgm(NULL, 0, EXEC_ASYNCRESULT, child_command, child_env, &child_codes, shell);
    free(child_env);
    free(child_command);
    free(payload);
    payload = NULL;
    if (rc != NO_ERROR) {
        char message[128];
        rex_text text;
        rex_text_init(&text, message, sizeof(message));
        (void)rex_text_append(&text, "cannot start shell (error ");
        (void)rex_text_append_ulong(&text, (unsigned long)rc);
        (void)rex_text_append(&text, ")");
        helper_failure(status_write, message);
        return 127;
    }
    child_pid = (int)child_codes.codeTerminate;
    if (child_pid <= 0) {
        helper_failure(status_write, "shell start returned no process");
        return 127;
    }
    {
        ULONG written = 0U;
        APIRET write_rc = DosWrite(status_write, "K", 1U, &written);
        if (write_rc != NO_ERROR || written != 1U) {
            rex_os2_kill_process_tree((PID)child_pid);
            cwait(&child_status, child_pid, WAIT_CHILD);
            return 127;
        }
    }
    rex_os2_close_handle(&status_write);
    if (close(0) != 0)
        rex_os2_log_failure(__FILE__, __LINE__, "close(0)", (APIRET)errno, 0UL);
    if (close(1) != 0)
        rex_os2_log_failure(__FILE__, __LINE__, "close(1)", (APIRET)errno, 1UL);
    if (close(2) != 0)
        rex_os2_log_failure(__FILE__, __LINE__, "close(2)", (APIRET)errno, 2UL);
    if (cwait(&child_status, child_pid, WAIT_CHILD) < 0)
        child_status = 1 << 8;
    exit_code = (child_status & 0xFF) == 0 ? ((child_status >> 8) & 0xFF) : 1;
    DosExit(EXIT_PROCESS, (ULONG)exit_code);
    return exit_code;
}
