#include "rex/rex_types.h"
#include "support/file_fixture.h"
int main(int argc, char **argv)
{
    const test_case_group *groups[] =
        {&file_read_cases, &file_write_cases, &file_edit_cases, &file_encoding_cases};
    return test_cases_main(argc, argv, groups, REX_ARRAY_SIZE(groups));
}
