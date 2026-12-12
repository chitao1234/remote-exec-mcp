#ifndef REX_TIME_H
#define REX_TIME_H

#include "rex/rex_types.h"

/* Absolute, process-wide monotonic time in milliseconds. */
typedef struct {
    rex_u64 ms;
} rex_time;

/* Relative duration in milliseconds. */
typedef struct {
    rex_u64 ms;
} rex_duration;

/* Implemented by the active platform backend. */
rex_time rex_time_now(void);

/* Extends a 32-bit millisecond counter into a monotonic 64-bit value.
   State must be protected by the caller when shared across threads. */
rex_time rex_time_extend_u32(rex_u32 raw, rex_u32 *last_raw, rex_u64 *epoch_ms);

REX_INLINE int rex_time_is_unset(rex_time value)
{
    return value.ms == 0U;
}

REX_INLINE rex_duration rex_duration_ms(rex_u64 ms)
{
    rex_duration value;

    value.ms = ms;
    return value;
}

REX_INLINE rex_u64 rex_duration_value(rex_duration value)
{
    return value.ms;
}

/* Clamp to the u32 millisecond timeout used by wait APIs. */
REX_INLINE rex_u32 rex_duration_timeout_ms(rex_duration span)
{
    if (span.ms > REX_U64_C(0xFFFFFFFF))
        return (rex_u32)REX_U64_C(0xFFFFFFFF);
    return (rex_u32)span.ms;
}

REX_INLINE rex_time rex_time_add(rex_time base, rex_duration span)
{
    rex_time value;

    value.ms = base.ms + span.ms;
    return value;
}

REX_INLINE rex_time rex_time_sub(rex_time base, rex_duration span)
{
    rex_time value;

    value.ms = base.ms - span.ms;
    return value;
}

REX_INLINE rex_duration rex_time_since(rex_time start, rex_time now)
{
    rex_duration value;

    value.ms = now.ms < start.ms ? 0U : now.ms - start.ms;
    return value;
}

/* Signed difference keeps deadlines valid across a source wrap as long as
   the compared interval stays below 2^63 milliseconds. */
REX_INLINE int rex_time_reached(rex_time now, rex_time deadline)
{
    return (rex_i64)(now.ms - deadline.ms) >= 0;
}

REX_INLINE int rex_time_before(rex_time now, rex_time deadline)
{
    return (rex_i64)(now.ms - deadline.ms) < 0;
}

REX_INLINE rex_duration rex_time_remaining(rex_time now, rex_time deadline)
{
    rex_duration value;

    value.ms = rex_time_reached(now, deadline) ? 0U : deadline.ms - now.ms;
    return value;
}

#endif
