#pragma once

#include <cstdint>
#include <string>

#include "core/logging.h"

// One candidate's continuous failure episode, owned by its connection loop.
// Logging history survives individual attempts; it never schedules retries.
class ReconnectDiagnostics {
public:
    struct Recovery {
        bool recovered;
        std::uint64_t duration_ms;
        std::uint64_t suppressed;
    };

    LogLevel failed(std::uint64_t now, const std::string& reason, bool rejected) {
        const bool first = !failing_;
        if (first) {
            failing_ = true;
            started_at_ = now;
        }
        const bool escalation = rejected && !rejected_seen_;
        rejected_seen_ = rejected_seen_ || rejected;
        const bool changed = reason != reported_reason_ || rejected != reported_rejected_;
        if (first || escalation || (changed && now - reported_at_ >= 30000U)) {
            reported_reason_ = reason;
            reported_rejected_ = rejected;
            reported_at_ = now;
            return rejected ? LOG_ERROR : LOG_WARN;
        }
        ++suppressed_;
        return LOG_DEBUG;
    }

    Recovery activated(std::uint64_t now) {
        const Recovery result{failing_, failing_ ? now - started_at_ : 0U, suppressed_};
        *this = ReconnectDiagnostics();
        return result;
    }

private:
    std::string reported_reason_;
    std::uint64_t started_at_ = 0U;
    std::uint64_t reported_at_ = 0U;
    std::uint64_t suppressed_ = 0U;
    bool failing_ = false;
    bool reported_rejected_ = false;
    bool rejected_seen_ = false;
};
