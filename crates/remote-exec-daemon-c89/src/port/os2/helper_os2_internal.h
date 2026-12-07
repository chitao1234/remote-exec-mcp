#ifndef REX_HELPER_OS2_INTERNAL_H
#define REX_HELPER_OS2_INTERNAL_H

#include "rex/rex_types.h"

#define REX_OS2_MAX_REQUEST (1024U * 1024U)

/* Same-binary parent/helper protocol: this fixed-width header is followed by
   workdir, shell and command bytes, without NUL terminators. The status pipe
   returns K once the shell starts, or E plus an error message through EOF.
   The parent owns helper PID and daemon pipe ends; the helper owns inherited
   pipe ends and the shell. Neither side borrows the other's runtime state. */
typedef struct {
    rex_u32 workdir_len;
    rex_u32 shell_len;
    rex_u32 command_len;
    rex_u32 flags;
} rex_helper_request;

enum {
    REX_HELPER_LOGIN = 1U
};

#if defined(REX_OS2_TEST)
void rex_os2_helper_test_fail_api(int which);
void rex_os2_helper_test_interrupt_api(int which);
unsigned rex_os2_helper_test_interrupt_count(void);
#endif

#endif
