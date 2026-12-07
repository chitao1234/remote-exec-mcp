#ifndef C89_TEST_CASE_H
#define C89_TEST_CASE_H

typedef struct {
    const char *name;
    void (*run)(void);
} test_case;

typedef struct {
    const test_case *cases;
    unsigned count;
} test_case_group;

/* The caller owns each case's fixture and cleanup. Assertions may fail fast;
   this runner does not attempt to unwind arbitrary C resource ownership. */
int test_cases_main(int argc, char **argv, const test_case_group *const *groups, unsigned count);
/* A void case records the reason, then returns through its normal cleanup. */
void test_case_skip(const char *reason);
/* Record a failed assertion while allowing the case to run its own cleanup. */
void test_case_fail(const char *file, unsigned line, const char *expression);

#endif
