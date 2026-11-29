#pragma once

#include <mutex>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>

#include "generated/wire_types.h"

class BlockingPool;
class EventLoop;
#include "platform/scoped_file.h"

// Bounded, offset-addressable replay log for one exec session. The selected
// backend is a private circular file or in-memory blocks; attach streams read
// absolute offsets and acknowledge bytes by advancing the logical head. Replay
// has no restart reader; its terminal result lives in the source owner.
class ExecReplayLog : public std::enable_shared_from_this<ExecReplayLog> {
public:
    static void validate_window(std::uint64_t window_bytes);
    ExecReplayLog(const std::string& path, std::uint64_t window_bytes);
    explicit ExecReplayLog(std::uint64_t memory_window_bytes);
    // Adopts a file already opened by the resource allocator, including on
    // construction failure. The allocator is responsible for exclusive create.
    ExecReplayLog(const std::string& path, std::uint64_t window_bytes, ScopedFile file);
    ~ExecReplayLog();

    ExecReplayLog(const ExecReplayLog&) = delete;
    ExecReplayLog& operator=(const ExecReplayLog&) = delete;

    bool append(const std::string& text);
    bool append(std::string&& text);
    bool trim_to(std::uint64_t through_offset);
    // Runtime I/O for a source shares one serial queue, including attachment
    // reads and trimming. The active work remains owned while pool admission
    // waits; availability notification is its only retry path.
    void configure_io(EventLoop* owner, BlockingPool* pool);
    void stop_io();
    // The completion runs on owner even when the worker throws. Accepted work
    // must not leave its capture/read/finalize owner waiting for a callback.
    void enqueue_io(std::function<void()> work, std::function<void(std::exception_ptr)> completed);
    bool finish_capture();
    void publish_terminal(const remote_exec::wire::SourceTerminal& terminal);

    // Keeps bytes from `offset` onward available to a polling reader. While a
    // floor is set, acknowledged trims cannot advance the earliest retained
    // offset past it. Window overflows still trim to keep the log bounded.
    void set_retention_floor(std::uint64_t offset);
    void clear_retention_floor();

    std::uint64_t earliest_offset() const;
    std::uint64_t total_bytes() const;
    bool terminal_published() const { return terminal_published_.load(); }
    std::shared_ptr<const remote_exec::wire::SourceTerminal> terminal() const;
    std::uint64_t subscribe(const std::function<void()>& changed);
    void unsubscribe(std::uint64_t subscription);
    bool has_subscribers() const;
    bool discarded() const { return discard_.load(); }
    std::uint64_t version() const;

    struct Snapshot {
        Snapshot() : discarded(false), earliest_offset(0U), total_bytes(0U), terminal() {}

        bool discarded;
        std::uint64_t earliest_offset;
        std::uint64_t total_bytes;
        std::shared_ptr<const remote_exec::wire::SourceTerminal> terminal;
    };
    Snapshot snapshot() const;

    struct ReadResult {
        ReadResult() : bytes(), from_offset(0U) {}

        std::string bytes;
        std::uint64_t from_offset;
    };
    // Ends at a UTF-8 boundary. A limit smaller than the first character
    // returns that character so a reader can always advance.
    ReadResult read(std::uint64_t from_offset, std::size_t max_bytes) const;
    // A caught-up reader can take the next committed file append directly.
    void expect_file_append(std::uint64_t offset);

    const std::string& path() const { return output_path_; }
    void mark_discard();
    bool discard_files(std::string* failure = nullptr);
#ifdef REMOTE_EXEC_CPP_TESTING
    void fail_next_trim_for_testing();
#endif

private:
    void changed_locked();
    void close_file();
    bool trim_to_locked(std::uint64_t through_offset);
    bool seek_to(std::uint64_t offset);
    bool append_file_locked(const std::string& text);
    bool append_memory_locked(std::string text);
    bool utf8_boundary_at_or_before(std::uint64_t target, std::uint64_t* aligned);
    void read_at(std::uint64_t offset, char* bytes, std::size_t size) const;
    struct IoWork;
    void dispatch_io(const std::shared_ptr<IoWork>& work);
    bool remove_file(std::string* failure = nullptr);
    bool removal_attempted_ = false;

    mutable std::mutex mutex_;
    std::map<std::uint64_t, std::function<void()>> subscribers_;
    std::atomic<std::uint64_t> version_{0U};
    std::uint64_t next_subscription_ = 1U;
    EventLoop* io_owner_ = nullptr;
    BlockingPool* io_pool_ = nullptr;
    std::mutex io_mutex_;
    std::deque<std::shared_ptr<IoWork>> io_queue_;
    std::shared_ptr<IoWork> io_active_;
    std::string output_path_;
    ScopedFile file_;
    struct MemoryBlock {
        std::uint64_t start;
        std::shared_ptr<const std::string> owner;
        std::size_t offset;
        std::size_t length;
    };
    bool memory_mode_;
    std::deque<MemoryBlock> memory_;
    std::atomic<std::uint64_t> expected_file_append_{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t file_append_offset_ = 0U;
    mutable std::string file_append_;
    std::uint64_t window_bytes_;
    std::uint64_t capacity_;
    std::uint64_t earliest_offset_;
    std::atomic<std::uint64_t> total_bytes_;
    std::shared_ptr<const remote_exec::wire::SourceTerminal> terminal_;
    std::atomic<bool> terminal_published_{false};
    bool retention_active_;
    std::uint64_t retention_floor_;
    std::atomic<bool> discard_;
#ifdef REMOTE_EXEC_CPP_TESTING
    bool fail_next_trim_for_testing_ = false;
#endif
};
