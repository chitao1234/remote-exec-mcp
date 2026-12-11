#include <errno.h>
#include <signal.h>

#include "rex/rex_stop.h"
#include "native_os2_internal.h"

static volatile sig_atomic_t rex_stop_flag;

static void stop_handler(int signal_number)
{
    rex_stop_flag = 1;
    /* OS/2 signal handlers are one-shot; keep the next signal graceful. */
    (void)signal(signal_number, stop_handler);
}

rex_result rex_stop_install(rex_error *err)
{
    if (signal(SIGTERM, stop_handler) == SIG_ERR) {
        rex_os2_log_failure(__FILE__, __LINE__, "signal(SIGTERM)", (APIRET)errno, 0UL);
        rex_error_set(err, REX_ERR_IO, "signal(SIGTERM) installation failed");
        return REX_ERR_IO;
    }
    if (signal(SIGINT, stop_handler) == SIG_ERR) {
        rex_os2_log_failure(__FILE__, __LINE__, "signal(SIGINT)", (APIRET)errno, 0UL);
        rex_error_set(err, REX_ERR_IO, "signal(SIGINT) installation failed");
        return REX_ERR_IO;
    }
    return REX_OK;
}

void rex_stop_reset(void)
{
    rex_stop_flag = 0;
}

void rex_stop_request(void)
{
    rex_stop_flag = 1;
}

int rex_stop_requested(void)
{
    return rex_stop_flag != 0;
}
