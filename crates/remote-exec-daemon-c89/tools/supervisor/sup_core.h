#ifndef REX_SUP_CORE_H
#define REX_SUP_CORE_H

#include <stddef.h>

/* Build the DosExecPgm argument block: "program\0arg1 arg2\0".
   argv[0] is the program name.  Returns 0 when the buffer is too small. */
int sup_build_args(char *out, size_t capacity, int argc, char **argv);

/* Format 0..8 uppercase hex digits into a NUL-terminated buffer. */
void sup_hex_text(char *out, unsigned long value, int digits);

/* Join a directory and file name with a backslash.  Returns 0 on overflow. */
int sup_join_path(char *out, size_t capacity, const char *dir, const char *name);

/* OS/2 guard page faults are normal sparse-stack growth. */
int sup_is_guard_page(unsigned long exception_number);

/* Validate a stack object range.  Returns 0 when it cannot be dumped. */
int sup_stack_range(
    unsigned long low,
    unsigned long high,
    unsigned long limit,
    unsigned long *start,
    unsigned long *end
);

#endif
