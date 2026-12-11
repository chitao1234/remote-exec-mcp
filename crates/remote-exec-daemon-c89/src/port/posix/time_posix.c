#include "rex/rex_time_raw.h"

#include <pthread.h>
#include <sys/time.h>

rex_time rex_time_now(void)
{
    static pthread_mutex_t clock_mutex = PTHREAD_MUTEX_INITIALIZER;
    static rex_u64 last_ms;
    struct timeval tv;
    rex_u64 raw;

    if (gettimeofday(&tv, NULL) != 0)
        raw = last_ms;
    else
        raw = (rex_u64)tv.tv_sec * 1000U + (rex_u64)(tv.tv_usec / 1000);
    if (pthread_mutex_lock(&clock_mutex) != 0)
        return rex_time_from_ms(raw < last_ms ? last_ms : raw);
    /* A wall-clock rollback must not move deadlines backwards. */
    if (raw < last_ms)
        raw = last_ms;
    else
        last_ms = raw;
    pthread_mutex_unlock(&clock_mutex);
    return rex_time_from_ms(raw);
}
