#include <stdio.h>
#include <string.h>

#include "rex/rex_config.h"
#include "rex/rex_core.h"
#include "rex/rex_log.h"
#include "rex/rex_port.h"

static void usage(const char *program)
{
    fprintf(stderr, "usage: %s [--self-test|--run] [config]\n", program);
}

int main(int argc, char **argv)
{
    rex_config config;
    rex_error err;
    rex_port *port;
    rex_core core;
    const char *config_path;
    rex_bool run;
    rex_bool self_test;
    rex_result result;
    int i;

    config_path = NULL;
    run = REX_FALSE;
    self_test = REX_FALSE;
    port = NULL;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--self-test") == 0) {
            self_test = REX_TRUE;
        } else if (strcmp(argv[i], "--run") == 0) {
            run = REX_TRUE;
        } else if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] == '-') {
            usage(argv[0]);
            return 2;
        } else {
            config_path = argv[i];
        }
    }

    rex_config_defaults(&config);
    rex_error_clear(&err);
    if (config_path != NULL) {
        result = rex_config_load(&config, config_path, &err);
        if (result != REX_OK) {
            fprintf(stderr, "config: %s\n", err.message);
            return 1;
        }
    }

    result = rex_port_open(&port, &err);
    if (result != REX_OK) {
        fprintf(stderr, "port: %s\n", err.message);
        return 1;
    }
    rex_port_set_log_level(port, config.log_level);

    result = rex_core_init(&core, port, &config, &err);
    if (result != REX_OK) {
        fprintf(stderr, "core: %s\n", err.message);
        rex_port_close(port);
        return 1;
    }

    rex_log(port, REX_LOG_INFO, "c89 daemon starting");

    if (run && strcmp(rex_port_name(port), "fake") == 0) {
        fprintf(stderr, "fake port has no event source; running self-test instead\n");
        run = REX_FALSE;
        self_test = REX_TRUE;
    }
    if (!run)
        self_test = REX_TRUE;

    if (run) {
        result = rex_core_run(&core, &err);
        if (result != REX_OK)
            fprintf(stderr, "run: %s\n", err.message);
    }
    if (self_test) {
        for (i = 0; i < 4; ++i) {
            result = rex_core_poll(&core, 0U, &err);
            if (result != REX_OK) {
                fprintf(stderr, "poll: %s\n", err.message);
                break;
            }
        }
    }

    rex_log(port, REX_LOG_INFO, "c89 daemon stopping");
    rex_core_shutdown(&core);
    rex_port_close(port);
    return (result == REX_OK) ? 0 : 1;
}
