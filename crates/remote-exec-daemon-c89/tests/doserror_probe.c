/*
 * Fault probe for the DosError popup test.  With FERR_DISABLEEXCEPTION the
 * null write terminates this process instead of waiting behind a system
 * popup.
 */

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>
#include <stdio.h>

int main(void)
{
    APIRET rc;

    rc = DosError(FERR_DISABLEHARDERR | FERR_DISABLEEXCEPTION);
    if (rc != NO_ERROR) {
        printf("probe DosError failed rc=%lu\n", (unsigned long)rc);
        fflush(stdout);
        return 3;
    }
    printf("doserror probe faulting\n");
    fflush(stdout);
    *(volatile int *)0 = 1;
    return 0;
}
