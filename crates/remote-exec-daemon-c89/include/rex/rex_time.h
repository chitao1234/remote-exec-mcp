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

/* Boundary and test conversions. Production code keeps rex_time values. */
rex_time rex_time_from_ms(rex_u64 ms);
rex_u64 rex_time_ms(rex_time value);
rex_u64 rex_now_ms(void);
int rex_time_is_unset(rex_time value);

rex_duration rex_duration_ms(rex_u64 ms);
rex_u64 rex_duration_value(rex_duration value);

rex_time rex_time_add(rex_time base, rex_duration span);
rex_time rex_time_sub(rex_time base, rex_duration span);
rex_duration rex_time_since(rex_time start, rex_time now);
int rex_time_reached(rex_time now, rex_time deadline);
int rex_time_before(rex_time now, rex_time deadline);
rex_duration rex_time_remaining(rex_time now, rex_time deadline);

#endif
