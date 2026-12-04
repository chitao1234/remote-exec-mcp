#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

#include "platform/socket.h"

struct EventLoopTimerQueue;

// Single-owner readiness loop. Descriptor state (add/remove/interest) is only
// touched by the loop thread; post(), stop(), and timer cancellation are safe
// from other threads. Destructors release all callbacks before loop state is
// torn down, so captured objects may call remove() or cancel_timer() safely.
class EventLoop {
public:
    struct TimerKey {
        TimerKey() : deadline(0U), id(0U) {}
        TimerKey(std::uint64_t when, std::uint64_t identity) : deadline(when), id(identity) {}
        bool operator==(const TimerKey& other) const {
            return deadline == other.deadline && id == other.id;
        }
        std::uint64_t deadline;
        std::uint64_t id;
    };

    // One owner holds the current arm. Cancelling prevents a callback which has
    // not been claimed, including one already listed as due on the loop.
    // Access to the same handle is serialized by its owner loop or an external
    // mutex; the queue synchronizes registrations, not concurrent handle edits.
    class Timer {
    public:
        Timer() = default;
        ~Timer();
        Timer(Timer&& other) noexcept;
        Timer& operator=(Timer&& other) noexcept;
        explicit operator bool() const { return key_.id != 0U; }
        bool cancel();
        // A callback consumes only its own arm, never a replacement timer.
        bool consume(const TimerKey& fired);
        Timer(const Timer&) = delete;
        Timer& operator=(const Timer&) = delete;

    private:
        friend struct EventLoopTimerQueue;
        Timer(std::weak_ptr<EventLoopTimerQueue> queue, const TimerKey& key)
            : queue_(std::move(queue)), key_(key) {}
        std::weak_ptr<EventLoopTimerQueue> queue_;
        TimerKey key_;
    };

    // capacity is the maximum number of watched sockets. Zero selects the
    // backend default; the Windows backend chunks large loops across multiple
    // select() sets so callers may request more than FD_SETSIZE.
    explicit EventLoop(std::size_t capacity = 0);
    ~EventLoop();

    bool valid() const;

    // Socket count this backend can watch, excluding the loop's own wakeup.
    static std::size_t max_watched_sockets();
    // Cross-thread snapshot; descriptor state remains owned by the loop.
    std::size_t watched_socket_count() const;

    bool add(
        SOCKET fd,
        int interest,
        const std::function<void(const SocketReadyEvents&)>& on_events
    );
    // add rejects an existing descriptor. Change interest in place, or remove
    // before installing another owner. Removal invalidates queued readiness;
    // it does not cancel native I/O or interrupt a callback already executing.
    // An old registration owner must not later call remove(fd) after that fd
    // has been installed for a different owner.
    bool set_interest(SOCKET fd, int interest);
    void remove(SOCKET fd);
    // Deferred FIFO dispatch, never inline. Stop ends dispatch; late handoffs
    // remain owned until teardown. Teardown closes admission before releasing
    // captures. Producers must be joined before destroying the loop itself.
    void post(std::function<void()> fn);
    // The key passed to fn is borrowed and remains valid only for the callback.
    Timer add_timer(std::uint64_t deadline_ms, std::function<void(const TimerKey&)> fn);
    bool cancel_timer(Timer& timer) { return timer.cancel(); }
    void run(); // One-shot; stop is a request, not a cleanup/join barrier.
    void stop();

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
