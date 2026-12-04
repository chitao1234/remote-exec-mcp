#pragma once

#include <mutex>

#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "core/event_loop.h"

// Shared only with outstanding handles. Queue membership is the sole pending
// state; the loop's due list contains keys, never another copy of a callback.
struct EventLoopTimerQueue : std::enable_shared_from_this<EventLoopTimerQueue> {
    using Callback = std::function<void(const EventLoop::TimerKey&)>;
    using Key = std::pair<std::uint64_t, std::uint64_t>;

    EventLoop::Timer add(std::uint64_t deadline, Callback callback);
    bool cancel(const EventLoop::TimerKey& key);
    void collect_due(std::uint64_t now, std::vector<EventLoop::TimerKey>* due);
    Callback claim(const EventLoop::TimerKey& key);
    bool next_deadline(std::uint64_t* deadline);
    void set_wake(std::function<void()> wake);
    void close();

private:
    std::mutex mutex_;
    std::map<Key, Callback> pending_;
    std::uint64_t next_id_ = 1U;
    bool closed_ = false;
    // Wake may acquire the loop work mutex; the runner never holds that mutex
    // while accessing this queue. close() disconnects wake before native teardown.
    std::function<void()> wake_;
};
