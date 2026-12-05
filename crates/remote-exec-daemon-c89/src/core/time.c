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

int rex_time_is_unset(rex_time value)
{
    return value.ms == 0U;
}

rex_duration rex_duration_ms(rex_u64 ms)
{
    rex_duration value;

    value.ms = ms;
    return value;
}

rex_u64 rex_duration_value(rex_duration value)
{
    return value.ms;
}

rex_u32 rex_duration_timeout_ms(rex_duration span)
{
    if (span.ms > REX_U64_C(0xFFFFFFFF))
        return (rex_u32)REX_U64_C(0xFFFFFFFF);
    return (rex_u32)span.ms;
}

rex_time rex_time_add(rex_time base, rex_duration span)
{
    return rex_time_from_ms(base.ms + span.ms);
}

rex_time rex_time_sub(rex_time base, rex_duration span)
{
    return rex_time_from_ms(base.ms - span.ms);
}

rex_duration rex_time_since(rex_time start, rex_time now)
{
    if (now.ms < start.ms)
        return rex_duration_ms(0U);
    return rex_duration_ms(now.ms - start.ms);
}

/* Signed difference keeps deadlines valid across a source wrap as long as
   the compared interval stays below 2^63 milliseconds. */
int rex_time_reached(rex_time now, rex_time deadline)
{
    return (rex_i64)(now.ms - deadline.ms) >= 0;
}

int rex_time_before(rex_time now, rex_time deadline)
{
    return (rex_i64)(now.ms - deadline.ms) < 0;
}

rex_duration rex_time_remaining(rex_time now, rex_time deadline)
{
    if (rex_time_reached(now, deadline))
        return rex_duration_ms(0U);
    return rex_duration_ms(deadline.ms - now.ms);
}
