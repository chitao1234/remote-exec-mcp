#include "rex/rex_utf8.h"

void rex_utf8_validator_init(rex_utf8_validator *validator)
{
    validator->first = 0U;
    validator->length = 0U;
    validator->offset = 0U;
    validator->failed = 0U;
}

rex_bool rex_utf8_validator_feed(rex_utf8_validator *validator, const rex_u8 *data, rex_size len)
{
    rex_size index;

    if (validator->failed)
        return REX_FALSE;
    if (data == NULL && len != 0U) {
        validator->failed = 1U;
        return REX_FALSE;
    }
    for (index = 0U; index < len; ++index) {
        rex_u8 next = data[index];

        if (validator->offset == 0U) {
            rex_size length = rex_utf8_sequence_length(next);

            if (length == 0U) {
                validator->failed = 1U;
                return REX_FALSE;
            }
            if (length != 1U) {
                validator->first = next;
                validator->length = (rex_u8)length;
                validator->offset = 1U;
            }
        } else {
            if (!rex_utf8_sequence_byte(validator->first, validator->offset, next)) {
                validator->failed = 1U;
                return REX_FALSE;
            }
            ++validator->offset;
            if (validator->offset == validator->length)
                validator->offset = 0U;
        }
    }
    return REX_TRUE;
}

rex_bool rex_utf8_validator_finish(const rex_utf8_validator *validator)
{
    return !validator->failed && validator->offset == 0U;
}

rex_bool rex_utf8_valid(const rex_u8 *data, rex_size len)
{
    rex_utf8_validator validator;

    rex_utf8_validator_init(&validator);
    return rex_utf8_validator_feed(&validator, data, len) && rex_utf8_validator_finish(&validator);
}
