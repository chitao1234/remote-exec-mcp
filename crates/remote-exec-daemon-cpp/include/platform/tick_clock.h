#pragma once

#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace platform {
namespace detail {

// A wrapping tick source must be sampled at least once per full 32-bit period.
// Active timers already resample while waiting; no background ticker is needed.
class TickCounter32 {
public:
    std::uint64_t extend(std::uint32_t tick) {
        elapsed_ += static_cast<std::uint32_t>(tick - previous_);
        previous_ = tick;
        return elapsed_;
    }

private:
    std::uint32_t previous_ = 0U;
    std::uint64_t elapsed_ = 0U;
};

// Read the native source under the same short, clock-private lock as extension.
// Sampling first and locking later can reorder concurrent samples into a false
// wrap. This native lock keeps platform.cpp independent of service mutex code.
class TickClock32 {
public:
    TickClock32() {
#ifdef _WIN32
        InitializeCriticalSection(&mutex_);
#else
        pthread_mutex_init(&mutex_, nullptr);
#endif
    }
    ~TickClock32() {
#ifdef _WIN32
        DeleteCriticalSection(&mutex_);
#else
        pthread_mutex_destroy(&mutex_);
#endif
    }
    template <typename ReadTick> std::uint64_t sample(ReadTick read) {
        Guard guard(*this);
        return ticks_.extend(read());
    }
    TickClock32(const TickClock32&) = delete;
    TickClock32& operator=(const TickClock32&) = delete;

private:
    struct Guard {
        explicit Guard(TickClock32& clock) : clock_(clock) {
#ifdef _WIN32
            EnterCriticalSection(&clock_.mutex_);
#else
            pthread_mutex_lock(&clock_.mutex_);
#endif
        }
        ~Guard() {
#ifdef _WIN32
            LeaveCriticalSection(&clock_.mutex_);
#else
            pthread_mutex_unlock(&clock_.mutex_);
#endif
        }
        TickClock32& clock_;
    };
#ifdef _WIN32
    CRITICAL_SECTION mutex_;
#else
    pthread_mutex_t mutex_;
#endif
    TickCounter32 ticks_;
};

} // namespace detail
} // namespace platform
