#include <stdio.h>
#include <string.h>

#include "rex/rex_platform.h"

#if defined(REX_PLATFORM_OS2)
#define INCL_DOS
#define INCL_DOSERRORS
#define INCL_DOSEXCEPTIONS
#include <os2.h>
#endif

#include "rex/rex_config.h"
#include "rex/rex_crash.h"
#include "rex/rex_core.h"
#include "rex/rex_log.h"
#include "rex/rex_runtime.h"
#include "rex/rex_reverse.h"
#include "rex/rex_stop.h"

static void usage(const char *program)
{
    fprintf(
        stderr,
        "usage: %s <config>\n"
        "       %s --self-test [config]\n",
        program,
        program
    );
}

static int program_main(int argc, char **argv)
{
    rex_config config;
    rex_error err;
    rex_loop *loop;
    rex_spawner *spawner;
    rex_core core;
    const char *config_path;
    rex_bool run;
    rex_bool self_test;
    rex_result result;
    int i;

    config_path = NULL;
    run = REX_FALSE;
    self_test = REX_FALSE;
    loop = NULL;
    spawner = NULL;

    if (argc > 1 && strcmp(argv[1], "--spawn-helper") == 0)
        return rex_spawn_helper(argc, argv);

    if (argc <= 1) {
        usage(argv[0]);
        return 2;
    }
    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--self-test") == 0) {
            self_test = REX_TRUE;
        } else if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] == '-') {
            usage(argv[0]);
            return 2;
        } else if (config_path != NULL) {
            usage(argv[0]);
            return 2;
        } else {
            config_path = argv[i];
        }
    }
    if (self_test) {
        run = REX_FALSE;
    } else {
        if (config_path == NULL) {
            usage(argv[0]);
            return 2;
        }
        run = REX_TRUE;
    }

    rex_config_defaults(&config);
    rex_error_clear(&err);
    if (config_path != NULL) {
        result = rex_config_load(&config, config_path, &err);
        if (result != REX_OK) {
            rex_log_line line;

            rex_log_begin(&line, REX_LOG_ERROR, "config", "load failed");
            rex_log_str(&line, "path", config_path);
            rex_log_str(&line, "message", err.message);
            rex_log_flush(&line);
            return 1;
        }
    }

    rex_log_set_level(config.log_level);
    /* A new daemon run starts with a clear stop request; installation only
       changes the process signal handlers. */
    rex_stop_reset();
    result = rex_stop_install(&err);
    if (result != REX_OK) {
        rex_log_line line;

        rex_log_begin(&line, REX_LOG_ERROR, "daemon", "stop installation failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", err.message);
        rex_log_flush(&line);
        return 1;
    }
    result = rex_loop_open(&loop, &err);
    if (result != REX_OK) {
        rex_log_line line;

        rex_log_begin(&line, REX_LOG_ERROR, "loop", "open failed");
        rex_log_str(&line, "message", err.message);
        rex_log_flush(&line);
        return 1;
    }
    result = rex_spawner_open(&spawner, &err);
    if (result != REX_OK) {
        rex_log_line line;

        rex_log_begin(&line, REX_LOG_ERROR, "spawner", "open failed");
        rex_log_str(&line, "message", err.message);
        rex_log_flush(&line);
        rex_loop_close(loop);
        return 1;
    }

    result = rex_core_init(&core, loop, spawner, &config, &err);
    if (result != REX_OK) {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_ERROR, "daemon", "core init failed");
        rex_log_result(&line, result);
        rex_log_str(&line, "message", err.message);
        rex_log_flush(&line);
        rex_spawner_close(spawner);
        rex_loop_close(loop);
        return 1;
    }

    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "daemon", "starting");
        rex_log_str(&line, "target", config.target);
        rex_log_flush(&line);
    }
    if (config.allowed_brokers_set && config.allowed_brokers[0] == '\0') {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_WARN, "config", "allowed_brokers is empty");
        rex_log_str(&line, "effect", "no broker can connect");
        rex_log_flush(&line);
    }

    if (run) {
        result = rex_reverse_run(&core, &err);
        if (result != REX_OK && core.stop_reason == REX_STOP_NONE) {
            rex_log_line line;
            rex_log_begin(&line, REX_LOG_ERROR, "reverse", "run failed");
            rex_log_result(&line, result);
            rex_log_str(&line, "message", err.message);
            rex_log_flush(&line);
            core.stop_reason = REX_STOP_ERROR;
        }
    }
    if (self_test)
        result = rex_core_self_test(&core, &err);

    {
        rex_log_line line;
        rex_log_begin(&line, REX_LOG_INFO, "daemon", "stopping");
        rex_log_str(&line, "reason", rex_stop_reason_name(core.stop_reason));
        rex_log_uint(
            &line,
            "uptime_ms",
            (unsigned long)rex_duration_value(rex_time_since(core.started, rex_time_now()))
        );
        rex_log_flush(&line);
    }
    rex_core_shutdown(&core);
    rex_spawner_close(spawner);
    rex_loop_close(loop);
    return (result == REX_OK) ? 0 : 1;
}

int main(int argc, char **argv)
{
    int result;
#if defined(REX_PLATFORM_OS2)
    APIRET dos_error_rc;
    /* Unregister before this frame returns to CRT process teardown. */
    EXCEPTIONREGISTRATIONRECORD record;

    /* Keep hard errors and exceptions in-process instead of system popups. */
    dos_error_rc = DosError(FERR_DISABLEHARDERR | FERR_DISABLEEXCEPTION);
    if (dos_error_rc != NO_ERROR) {
        rex_log_line line;

        rex_log_begin(&line, REX_LOG_ERROR, "daemon", "cannot disable OS/2 popups");
        rex_log_apiret(&line, (unsigned long)dos_error_rc);
        rex_log_flush(&line);
    }
    rex_crash_install(&record);
#endif
    result = program_main(argc, argv);
#if defined(REX_PLATFORM_OS2)
    DosUnsetExceptionHandler(&record);
#endif
    return result;
}
