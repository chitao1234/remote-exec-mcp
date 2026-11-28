#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>
#include <stdio.h>

int main(void)
{
    printf("supervisor probe\n");
    fflush(stdout);
    *(volatile int *)0 = 1;
    return 0;
}
