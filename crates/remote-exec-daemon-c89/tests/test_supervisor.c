#include <stdio.h>
#include <string.h>

#include "sup_core.h"

static unsigned checks;
static unsigned failures;

static void check(int condition, const char *what)
{
    ++checks;
    if (!condition) {
        printf("FAIL %s\n", what);
        ++failures;
    }
}

static void check_text(const char *actual, const char *expected, const char *what)
{
    check(strcmp(actual, expected) == 0, what);
    if (strcmp(actual, expected) != 0)
        printf("  expected=%s actual=%s\n", expected, actual);
}

int main(void)
{
    char buffer[64];
    unsigned long start = 0UL;
    unsigned long end = 0UL;
    char *one[] = { "prog.exe" };
    char *two[] = { "prog.exe", "arg1", "arg2" };

    check(sup_build_args(buffer, sizeof(buffer), 1, one), "args one");
    check(memcmp(buffer, "prog.exe\0\0", 10U) == 0, "args one text");
    check(sup_build_args(buffer, sizeof(buffer), 3, two), "args three");
    check(
        memcmp(buffer, "prog.exe\0arg1 arg2\0", 19U) == 0,
        "args three text"
    );
    check(!sup_build_args(buffer, 4U, 3, two), "args overflow");
    check(!sup_build_args(buffer, sizeof(buffer), 0, one), "args empty");

    sup_hex_text(buffer, 0x1234ABCDUL, 8);
    check_text(buffer, "1234ABCD", "hex full");
    sup_hex_text(buffer, 0x1234ABCDUL, 4);
    check_text(buffer, "ABCD", "hex short");
    sup_hex_text(buffer, 0UL, 8);
    check_text(buffer, "00000000", "hex zero");
    sup_hex_text(buffer, 0UL, 0);
    check_text(buffer, "", "hex no digits");

    check(
        sup_join_path(buffer, sizeof(buffer), "C:\\TMP", "C89DBG.LOG"),
        "path join"
    );
    check_text(buffer, "C:\\TMP\\C89DBG.LOG", "path join text");
    check(
        sup_join_path(buffer, sizeof(buffer), "C:\\TMP\\", "C89DBG.BIN"),
        "path trailing"
    );
    check_text(buffer, "C:\\TMP\\C89DBG.BIN", "path trailing text");
    check(!sup_join_path(buffer, 8U, "C:\\TMP", "C89DBG.LOG"), "path overflow");

    check(sup_is_guard_page(0x80000001UL), "guard page yes");
    check(!sup_is_guard_page(0x80010001UL), "guard page grow");
    check(!sup_is_guard_page(0xC0000005UL), "guard page access");

    check(
        sup_stack_range(0x260000UL, 0x662000UL, 64UL * 1024UL * 1024UL,
                        &start, &end),
        "stack range"
    );
    check(start == 0x260000UL && end == 0x662000UL, "stack range text");
    check(!sup_stack_range(0x662000UL, 0x260000UL, 64UL * 1024UL * 1024UL,
                           &start, &end),
          "stack reversed");
    check(!sup_stack_range(0UL, 0x7000000UL, 64UL * 1024UL * 1024UL,
                           &start, &end),
          "stack too large");

    if (failures != 0U) {
        printf("%u supervisor check(s) failed\n", failures);
        return 1;
    }
    printf("supervisor core tests passed (%u checks)\n", checks);
    return 0;
}
