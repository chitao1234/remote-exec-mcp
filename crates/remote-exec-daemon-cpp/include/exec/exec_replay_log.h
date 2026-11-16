#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "generated/wire_types.h"
#include "platform/basic_mutex.h"

class BlockingPool;
class EventLoop;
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
class ExecReplayLog : public std::enable_shared_from_this<ExecReplayLog> {
public:
    ExecReplayLog(const std::string& session_dir, std::uint64_t window_bytes);
    ~ExecReplayLog();

    ExecReplayLog(const ExecReplayLog&) = delete;
    ExecReplayLog& operator=(const ExecReplayLog&) = delete;

    bool append(const std::string& text);
    bool trim_to(std::uint64_t through_offset, bool record_gap);
    // Runtime I/O for a source shares one serial queue, including attachment
    // reads and trimming. The active work remains owned while pool admission
    // waits; availability notification is its only retry path.
    void configure_io(EventLoop* owner, BlockingPool* pool);
    void stop_io();
    void enqueue_io(const std::function<void()>& work);
    bool write_terminal(const remote_exec::wire::SourceTerminal& terminal);
    void publish_terminal(const remote_exec::wire::SourceTerminal& terminal);

    // Keeps bytes from `offset` onward available to a polling reader. While a
    // floor is set, acknowledged trims cannot advance the earliest retained
    // offset past it. Window overflows still trim to keep the log bounded.
    void set_retention_floor(std::uint64_t offset);
    void clear_retention_floor();

    std::uint64_t earliest_offset() const;
    std::uint64_t total_bytes() const;
    std::shared_ptr<const remote_exec::wire::SourceTerminal> terminal() const;
    std::uint64_t subscribe(const std::function<void()>& changed);
    void unsubscribe(std::uint64_t subscription);
    bool has_subscribers() const;
    bool discarded() const { return discard_.load(); }
    std::uint64_t version() const;

    struct Snapshot {
        Snapshot() : discarded(false), earliest_offset(0U), total_bytes(0U), terminal(), gaps() {}

        bool discarded;
        std::uint64_t earliest_offset;
        std::uint64_t total_bytes;
        std::shared_ptr<const remote_exec::wire::SourceTerminal> terminal;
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
    bool discard_files();

private:
    void changed_locked();
    bool open_file();
    void close_file();
    bool trim_to_locked(std::uint64_t through_offset, bool record_overflow);
    bool seek_to(std::uint64_t offset);
    std::uint64_t utf8_boundary_at_or_before(std::uint64_t target);
    bool rewrite_suffix(std::uint64_t aligned);
    struct IoWork;
    void dispatch_io(const std::shared_ptr<IoWork>& work);
    void record_gap(std::uint64_t from_offset, std::uint64_t to_offset);
    bool remove_session_dir();

    mutable BasicMutex mutex_;
    mutable BasicMutex subscribers_mutex_;
    mutable BasicMutex terminal_mutex_;
    std::map<std::uint64_t, std::function<void()>> subscribers_;
    std::atomic<std::uint64_t> version_{0U};
    std::uint64_t next_subscription_ = 1U;
    EventLoop* io_owner_ = nullptr;
    BlockingPool* io_pool_ = nullptr;
    BasicMutex io_mutex_;
    std::deque<std::shared_ptr<IoWork>> io_queue_;
    std::shared_ptr<IoWork> io_active_;
    std::string session_dir_;
    std::string output_path_;
    std::string exit_path_;
    ScopedFile file_;
    std::uint64_t window_bytes_;
    std::uint64_t earliest_offset_;
    std::atomic<std::uint64_t> total_bytes_;
    std::shared_ptr<const remote_exec::wire::SourceTerminal> terminal_;
    std::vector<ExecReplayGap> gaps_;
    bool retention_active_;
    std::uint64_t retention_floor_;
    std::atomic<bool> discard_;
};
