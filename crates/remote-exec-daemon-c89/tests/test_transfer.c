#include "rex/rex_log.h"
#include "transfer/cases.h"

int main(int argc, char **argv)
{
    const test_case_group *groups[] = {
        &transfer_export_cases,
        &transfer_import_cases,
        &transfer_delivery_cases,
        &transfer_rules_cases
    };
    rex_log_set_level(REX_LOG_OFF);
    return test_cases_main(argc, argv, groups, REX_ARRAY_SIZE(groups));
}
