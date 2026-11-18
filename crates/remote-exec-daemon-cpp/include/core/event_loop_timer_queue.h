#pragma once

#include <functional>
#include <map>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "core/event_loop.h"
#include "platform/basic_mutex.h"

// Shared only with outstanding handles. Queue membership is the sole pending
// state; the loop's due list contains keys, never another copy of a callback.
struct EventLoopTimerQueue : std::enable_shared_from_this<EventLoopTimerQueue> {
    using Callback = std::function<void(EventLoop::TimerKey)>;
    using Key = std::pair<std::uint64_t, std::uint64_t>;

    EventLoop::Timer add(std::uint64_t deadline, Callback callback);
    bool cancel(EventLoop::TimerKey key);
    void collect_due(std::uint64_t now, std::vector<EventLoop::TimerKey>* due);
    Callback claim(EventLoop::TimerKey key);
    bool next_deadline(std::uint64_t* deadline);
    void set_wake(std::function<void()> wake);
    void set_runner();
    void close();

private:
    BasicMutex mutex_;
    std::map<Key, Callback> pending_;
    std::uint64_t next_id_ = 1U;
    bool closed_ = false;
    std::thread::id runner_;
    // Only the nonblocking wake write runs under the queue lock. close() clears
    // it before the backend closes its wake descriptor.
    std::function<void()> wake_;
};
