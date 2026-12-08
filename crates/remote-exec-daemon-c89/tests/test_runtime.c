#include "support/test_case.h"

extern const test_case_group runtime_exec_cases;
extern const test_case_group runtime_output_cases;
extern const test_case_group runtime_link_cases;
extern const test_case_group runtime_transport_cases;
extern const test_case_group runtime_transfer_cases;
extern const test_case_group runtime_file_cases;

int main(int argc, char **argv)
{
    const test_case_group *groups[] = {
        &runtime_exec_cases,
        &runtime_output_cases,
        &runtime_link_cases,
        &runtime_transport_cases,
        &runtime_transfer_cases,
        &runtime_file_cases
    };
    return test_cases_main(argc, argv, groups, sizeof(groups) / sizeof(groups[0]));
}
