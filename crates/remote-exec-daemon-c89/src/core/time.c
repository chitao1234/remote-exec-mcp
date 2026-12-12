#include "rex/rex_time.h"
#include "rex/rex_time_raw.h"

rex_time rex_time_from_ms(rex_u64 ms)
{
    rex_time value;

    value.ms = ms;
    return value;
}

rex_time rex_time_extend_u32(rex_u32 raw, rex_u32 *last_raw, rex_u64 *epoch_ms)
{
    if (raw < *last_raw) {
        if ((rex_u32)(*last_raw - raw) > 0x80000000UL)
            *epoch_ms += REX_U64_C(0x100000000);
        else
            raw = *last_raw;
    }
    *last_raw = raw;
    return rex_time_from_ms(*epoch_ms + (rex_u64)raw);
}

rex_u64 rex_time_ms(rex_time value)
{
    return value.ms;
}
