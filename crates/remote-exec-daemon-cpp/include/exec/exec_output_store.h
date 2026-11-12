#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "platform/basic_mutex.h"

struct ExecOutputGap {
    ExecOutputGap() : from_offset(0U), to_offset(0U) {}
    ExecOutputGap(std::uint64_t from, std::uint64_t to) : from_offset(from), to_offset(to) {}

    std::uint64_t from_offset;
    std::uint64_t to_offset;
};

// Bounded, offset-addressable replay window for one exec session. The exec
// service appends canonical output continuously; attach streams read it by
// absolute offset and trim it with acknowledgements.
class ExecOutputStore {
public:
    explicit ExecOutputStore(std::size_t window_bytes);

    ExecOutputStore(const ExecOutputStore&) = delete;
    ExecOutputStore& operator=(const ExecOutputStore&) = delete;

    void append(const std::string& text);
    void trim_to(std::uint64_t through_offset);
    void finish(int exit_code, bool signaled, std::uint64_t wall_time_ms);

    // Keeps bytes from `offset` onward available to a polling reader. While a
    // floor is set, acknowledgements and window trimming cannot advance the
    // earliest retained offset past it.
    void set_retention_floor(std::uint64_t offset);
    void clear_retention_floor();

    std::uint64_t earliest_offset() const;
    std::uint64_t total_bytes() const;
    bool finished() const;

    struct Snapshot {
        Snapshot()
            : earliest_offset(0U), total_bytes(0U), finished(false), exit_code(0), signaled(false),
              wall_time_ms(0U), gaps() {}

        std::uint64_t earliest_offset;
        std::uint64_t total_bytes;
        bool finished;
        int exit_code;
        bool signaled;
        std::uint64_t wall_time_ms;
        std::vector<ExecOutputGap> gaps;
    };
    Snapshot snapshot() const;

    struct ReadResult {
        ReadResult() : bytes(), from_offset(0U) {}

        std::string bytes;
        std::uint64_t from_offset;
    };
    ReadResult read(std::uint64_t from_offset, std::size_t max_bytes) const;

private:
    void record_gap(std::uint64_t from_offset, std::uint64_t to_offset);

    mutable BasicMutex mutex_;
    std::string buffer_;
    std::uint64_t earliest_offset_;
    std::uint64_t total_bytes_;
    std::size_t window_bytes_;
    bool finished_;
    int exit_code_;
    bool signaled_;
    std::uint64_t wall_time_ms_;
    std::vector<ExecOutputGap> gaps_;
    bool retention_active_;
    std::uint64_t retention_floor_;
};
