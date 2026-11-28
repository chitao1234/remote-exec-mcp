/*
 * DosError popup test.
 *
 * Starts doserror-probe.exe, which disables hard-error and exception popups
 * and then writes to a null pointer.  The probe must exit abnormally within
 * the timeout.  A hang means the system popup path was not disabled.
 */

#define INCL_DOS
#define INCL_DOSERRORS
#define INCL_DOSPROCESS
#include <os2.h>
#include <stdio.h>
#include <string.h>

#include "rex/rex_types.h"

#define TEST_TIMEOUT_MS 10000U
#define TEST_POLL_MS 100U
#define TEST_PATH_BYTES 512U

static void directory_of(const char *path, char *out, size_t capacity)
{
    const char *slash = strrchr(path, '\\');
    const char *other = strrchr(path, '/');
    size_t length;

    if (other != NULL && (slash == NULL || other > slash))
        slash = other;
    if (slash == NULL) {
        strcpy(out, ".");
        return;
    }
    length = (size_t)(slash - path);
    if (length >= capacity)
        length = capacity - 1U;
    memcpy(out, path, length);
    out[length] = '\0';
}

int main(int argc, char **argv)
{
    char directory[TEST_PATH_BYTES];
    char probe[TEST_PATH_BYTES];
    char args[TEST_PATH_BYTES];
    char object[CCHMAXPATH];
    RESULTCODES codes;
    APIRET rc;
    PID pid;
    PID waited_pid = 0U;
    ULONG waited = 0U;
    size_t used;

    REX_UNUSED(argc);
    directory_of(argv[0], directory, sizeof(directory));
    snprintf(probe, sizeof(probe), "%s\\c89-doserror-probe.exe", directory);
    used = strlen(probe) + 1U;
    memcpy(args, probe, used);

    object[0] = '\0';
    rc = DosExecPgm(
        object,
        (LONG)sizeof(object),
        EXEC_ASYNCRESULT,
        args,
        NULL,
        &codes,
        probe
    );
    if (rc != NO_ERROR) {
        printf("FAIL cannot start probe rc=%lu\n", (unsigned long)rc);
        return 1;
    }
    pid = (PID)codes.codeTerminate;
    for (;;) {
        rc = DosWaitChild(
            DCWA_PROCESS,
            DCWW_NOWAIT,
            &codes,
            &waited_pid,
            pid
        );
        if (rc == NO_ERROR)
            break;
        if (rc != ERROR_CHILD_NOT_COMPLETE) {
            printf("FAIL wait failed rc=%lu\n", (unsigned long)rc);
            return 1;
        }
        if (waited >= TEST_TIMEOUT_MS) {
            APIRET kill_rc = DosKillProcess(DKP_PROCESS, pid);

            printf(
                "FAIL probe did not exit within %lu ms; popup not disabled "
                "(kill rc=%lu)\n",
                (unsigned long)TEST_TIMEOUT_MS,
                (unsigned long)kill_rc
            );
            return 1;
        }
        DosSleep(TEST_POLL_MS);
        waited += TEST_POLL_MS;
    }
    /* Exiting within the timeout is the result; the termination details
       are diagnostic only.  A hang behind a system popup is the failure. */
    printf(
        "doserror test passed (terminate=%lu code=%lu)\n",
        (unsigned long)codes.codeTerminate,
        (unsigned long)codes.codeResult
    );
    return 0;
}
