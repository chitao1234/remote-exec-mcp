#include "test_case.h"

#include <stdio.h>
#include <string.h>

static const char *skip_reason;
static int case_failed;

void test_case_fail(const char *file, unsigned line, const char *expression)
{
    fprintf(stderr, "FAIL %s:%u: %s\n", file, line, expression);
    case_failed = 1;
}

void test_case_skip(const char *reason)
{
    skip_reason = reason != NULL ? reason : "unsupported";
}

static void usage(const char *program)
{
    fprintf(stderr, "usage: %s [--list | --case name | --help]\n", program);
}

int test_cases_main(int argc, char **argv, const test_case_group *const *groups, unsigned count)
{
    const char *selected = NULL;
    int list = 0;
    unsigned group;
    unsigned passed = 0U;
    unsigned failed = 0U;
    unsigned skipped = 0U;
    unsigned matched = 0U;

    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        usage(argv[0]);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--list") == 0)
        list = 1;
    else if (argc == 3 && strcmp(argv[1], "--case") == 0)
        selected = argv[2];
    else if (argc != 1) {
        usage(argv[0]);
        return 2;
    }
    for (group = 0U; group < count; ++group) {
        unsigned index;
        for (index = 0U; index < groups[group]->count; ++index) {
            const test_case *item = &groups[group]->cases[index];
            if (selected == NULL || strcmp(selected, item->name) == 0)
                ++matched;
        }
    }
    if (selected != NULL && matched != 1U) {
        fprintf(stderr, "unknown or duplicate test case: %s\n", selected);
        return 2;
    }
    for (group = 0U; group < count; ++group) {
        unsigned index;
        for (index = 0U; index < groups[group]->count; ++index) {
            const test_case *item = &groups[group]->cases[index];
            if (selected != NULL && strcmp(selected, item->name) != 0)
                continue;
            if (list) {
                puts(item->name);
                continue;
            }
            printf("CASE %s\n", item->name);
            fflush(stdout);
            skip_reason = NULL;
            case_failed = 0;
            item->run();
            if (case_failed) {
                printf("FAIL %s\n", item->name);
                ++failed;
            } else if (skip_reason != NULL) {
                printf("SKIP %s (%s)\n", item->name, skip_reason);
                ++skipped;
            } else {
                printf("PASS %s\n", item->name);
                ++passed;
            }
        }
    }
    if (!list)
        printf("%u passed, %u failed, %u skipped\n", passed, failed, skipped);
    return failed != 0U ? 1 : 0;
}
