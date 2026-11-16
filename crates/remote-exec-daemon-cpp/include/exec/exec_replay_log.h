#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "platform/basic_mutex.h"
#include "platform/scoped_file.h"

struct ExecReplayGap {
    ExecReplayGap() : from_offset(0U), to_offset(0U) {}
    ExecReplayGap(std::uint64_t from, std::uint64_t to) : from_offset(from), to_offset(to) {}

    std::uint64_t from_offset;
    std::uint64_t to_offset;
};

// Bounded, offset-addressable replay log for one exec session. Output is
// appended to output.log under the session directory; attach streams read it by
// absolute offset and acknowledge bytes so the log can trim its prefix. Exit
// state is written to exit.json next to the log.
class ExecReplayLog {
public:
    ExecReplayLog(const std::string& session_dir, std::uint64_t window_bytes);
    ~ExecReplayLog();

    ExecReplayLog(const ExecReplayLog&) = delete;
    ExecReplayLog& operator=(const ExecReplayLog&) = delete;

    bool append(const std::string& text);
    bool trim_to(std::uint64_t through_offset, bool record_gap);
    bool finish(int exit_code, int signal, std::uint64_t wall_time_ms);

    // Keeps bytes from `offset` onward available to a polling reader. While a
    // floor is set, acknowledged trims cannot advance the earliest retained
    // offset past it. Window overflows still trim to keep the log bounded.
    void set_retention_floor(std::uint64_t offset);
    void clear_retention_floor();

    std::uint64_t earliest_offset() const;
    std::uint64_t total_bytes() const;
    bool finished() const;
    std::uint64_t subscribe(const std::function<void()>& changed);
    void unsubscribe(std::uint64_t subscription);
    bool has_subscribers() const;
    bool discarded() const { return discard_.load(); }
    void fail(const std::string& message);
    std::string failure() const;
    std::uint64_t version() const;

    struct Snapshot {
        Snapshot()
            : discarded(false), earliest_offset(0U), total_bytes(0U), finished(false), exit_code(0),
              signaled(false), wall_time_ms(0U), gaps() {}

        std::string failure;
        bool discarded;
        std::uint64_t earliest_offset;
        std::uint64_t total_bytes;
        bool finished;
        int exit_code;
        int signal;
        bool signaled;
        std::uint64_t wall_time_ms;
        std::vector<ExecReplayGap> gaps;
    };
    Snapshot snapshot() const;

    struct ReadResult {
        ReadResult() : bytes(), from_offset(0U) {}

        std::string bytes;
        std::uint64_t from_offset;
    };
    ReadResult read(std::uint64_t from_offset, std::size_t max_bytes) const;

    const std::string& session_dir() const { return session_dir_; }
    void mark_discard();
    void discard_files();

private:
    void changed_locked();
    bool open_file();
    void close_file();
    bool trim_to_locked(std::uint64_t through_offset, bool record_overflow);
    bool seek_to(std::uint64_t offset);
    std::uint64_t utf8_boundary_at_or_before(std::uint64_t target);
    bool rewrite_suffix(std::uint64_t aligned);
    bool write_exit_record();
    void record_gap(std::uint64_t from_offset, std::uint64_t to_offset);
    void remove_session_dir();

    mutable BasicMutex mutex_;
    mutable BasicMutex subscribers_mutex_;
    std::map<std::uint64_t, std::function<void()>> subscribers_;
    std::atomic<std::uint64_t> version_{0U};
    std::uint64_t next_subscription_ = 1U;
    std::string failure_;
    std::string session_dir_;
    std::string output_path_;
    std::string exit_path_;
    ScopedFile file_;
    std::uint64_t window_bytes_;
    std::uint64_t earliest_offset_;
    std::uint64_t total_bytes_;
    bool finished_;
    bool signaled_;
    int signal_;
    int exit_code_;
    std::uint64_t wall_time_ms_;
    std::vector<ExecReplayGap> gaps_;
    bool retention_active_;
    std::uint64_t retention_floor_;
    std::atomic<bool> discard_;
};
