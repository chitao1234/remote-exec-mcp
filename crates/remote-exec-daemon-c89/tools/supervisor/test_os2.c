/*
 * OS/2 integration test for the supervising debugger.
 *
 * Runs supervisor.exe against supervisor-probe.exe, which writes to a null
 * pointer, and checks that C89DBG.LOG contains the access violation and a
 * stack dump.  Run this from anywhere; paths are derived from argv[0].
 */

#define INCL_DOS
#define INCL_DOSPROCESS
#define INCL_DOSERRORS
#include <os2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rex/rex_types.h"

#define TEST_PATH_BYTES 512U
#define TEST_LOG_BYTES (64U * 1024U)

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

static int read_file(const char *path, char *out, size_t capacity)
{
    FILE *file = fopen(path, "rb");
    size_t got;

    if (file == NULL)
        return 0;
    got = fread(out, 1U, capacity - 1U, file);
    fclose(file);
    out[got] = '\0';
    return 1;
}

int main(int argc, char **argv)
{
    char directory[TEST_PATH_BYTES];
    char supervisor[TEST_PATH_BYTES];
    char probe[TEST_PATH_BYTES];
    char log_path[TEST_PATH_BYTES];
    char bin_path[TEST_PATH_BYTES];
    char args[TEST_PATH_BYTES * 2U];
    static char log[TEST_LOG_BYTES];
    char object[CCHMAXPATH];
    RESULTCODES codes;
    APIRET rc;
    size_t used;
    int failures = 0;

    REX_UNUSED(argc);
    directory_of(argv[0], directory, sizeof(directory));
    snprintf(supervisor, sizeof(supervisor), "%s\\supervisor.exe", directory);
    snprintf(probe, sizeof(probe), "%s\\supervisor-probe.exe", directory);
    snprintf(log_path, sizeof(log_path), "%s\\C89DBG.LOG", directory);
    snprintf(bin_path, sizeof(bin_path), "%s\\C89DBG.BIN", directory);
    used = strlen(supervisor) + 1U;
    memcpy(args, supervisor, used);
    snprintf(
        args + used,
        sizeof(args) - used,
        "--log-dir %s %s",
        directory,
        probe
    );

    remove(log_path);
    remove(bin_path);
    object[0] = '\0';
    rc = DosExecPgm(
        object,
        (LONG)sizeof(object),
        EXEC_SYNC,
        args,
        NULL,
        &codes,
        supervisor
    );
    if (rc != NO_ERROR) {
        printf("FAIL supervisor start rc=%lu\n", (unsigned long)rc);
        return 1;
    }
    if (codes.codeResult != 0) {
        printf("FAIL supervisor exit=%lu\n", (unsigned long)codes.codeResult);
        ++failures;
    }
    if (!read_file(log_path, log, sizeof(log))) {
        printf("FAIL cannot read %s\n", log_path);
        return 1;
    }
    if (strstr(log, "num=C0000005") == NULL) {
        printf("FAIL log has no access violation\n");
        ++failures;
    }
    if (strstr(log, "--- exception ---") == NULL) {
        printf("FAIL log has no exception header\n");
        ++failures;
    }
    if (strstr(log, "memory_start=") == NULL) {
        printf("FAIL log has no stack dump\n");
        ++failures;
    }
    if (failures != 0) {
        printf("%d supervisor check(s) failed\n", failures);
        return 1;
    }
    printf("supervisor os2 test passed\n");
    return 0;
}
