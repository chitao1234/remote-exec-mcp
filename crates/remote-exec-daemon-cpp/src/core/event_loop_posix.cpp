#include "platform/platform_macro.h"
#include <cstdint>
#include <mutex>
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX

#include "core/event_loop.h"
#include "core/event_loop_timer_queue.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <deque>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

#include <poll.h>

#include "core/logging.h"
#include "platform/platform.h"
#include "platform/posix_eintr.h"
#include "platform/posix_fd.h"

namespace {

const int MAX_POLL_TIMEOUT_MS = 60000;
const std::size_t MAX_WATCHED_SOCKETS = 4096U;

short poll_events(int interest) {
    short events = 0;
    if ((interest & IO_READ) != 0)
        events |= POLLIN;
    if ((interest & IO_WRITE) != 0)
        events |= POLLOUT;
    return events;
}

struct ReadyEvent {
    ReadyEvent(SOCKET value, std::uint64_t identity, const SocketReadyEvents& ready)
        : fd(value), registration(identity), events(ready) {}
    SOCKET fd;
    std::uint64_t registration;
    SocketReadyEvents events;
};

} // namespace

struct EventLoop::Impl {
    struct Entry {
        Entry() : interest(0), watch_index(0U), registration(0U) {}
        int interest;
        std::size_t watch_index;
        std::uint64_t registration;
        std::function<void(const SocketReadyEvents&)> on_events;
    };

    Impl() : wake_read(-1), wake_write(-1), capacity(MAX_WATCHED_SOCKETS) {}

    std::map<SOCKET, Entry> fds;
    std::atomic<std::size_t> watched{0U};
    std::deque<std::function<void()>> posted;
    std::shared_ptr<EventLoopTimerQueue> timers{new EventLoopTimerQueue()};
    std::mutex mutex;
    int wake_read;
    int wake_write;
    enum class State : std::uint8_t { Open, StopRequested, Closed };
    State state = State::Open;
    // Protected with posted/stop by mutex. Only a prepared native wait needs
    // notification; every native wake write runs under that same mutex.
    bool wake_armed = false;
    const char* wake_failure = nullptr;
    int wake_failure_error = 0;
    int deferred_wake_error = 0;
    std::size_t capacity;
    bool watchers_dirty = true;
    std::vector<struct pollfd> poll_fds;
    std::vector<SOCKET> poll_sockets;
    std::vector<ReadyEvent> ready_events;
    std::uint64_t next_registration = 1U;

    void notify_locked() {
        if (!wake_armed || wake_failure)
            return;
        const char byte = 1;
        const auto sent = posix_fd::write_retry(wake_write, &byte, 1);
        if (sent == 1) {
            wake_armed = false;
            deferred_wake_error = 0;
            return;
        }
        const int error = sent < 0 ? errno : 0;
        if (error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS || error == ENOMEM) {
            deferred_wake_error = error;
            return;
        }
        wake_failure = "event loop wake write failed or made no progress";
        wake_failure_error = error;
    }

    void finish_wait(bool wake_ready) {
        std::lock_guard<std::mutex> lock(mutex);
        wake_armed = false;
        if (!wake_ready)
            return;
        char buffer[256];
        for (;;) {
            const auto count = posix_fd::read_retry(wake_read, buffer, sizeof(buffer));
            if (count > 0)
                continue;
            const int error = count < 0 ? errno : 0;
            if (error == EAGAIN || error == EWOULDBLOCK)
                return;
            if (!wake_failure) {
                wake_failure = count == 0 ? "event loop wake read reached unexpected EOF"
                                          : "event loop wake read failed";
                wake_failure_error = error;
            }
            return;
        }
    }

    bool stopping(int* reported_deferred) {
        const char* operation;
        int error, deferred;
        bool stop;
        {
            std::lock_guard<std::mutex> lock(mutex);
            operation = wake_failure;
            error = wake_failure_error;
            deferred = deferred_wake_error;
            stop = state != State::Open;
        }
        // Producers may include Timer destructors. Report failures here on the
        // owner thread, without throwing after a post has already been accepted.
        if (operation)
            throw std::runtime_error(
                error ? std::string(operation) + ": " + errno_error::message_from_errno(error)
                      : std::string(operation)
            );
        if (deferred != *reported_deferred) {
            if (deferred)
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "event_loop",
                    std::string("event loop wake write deferred: ")
                        + errno_error::message_from_errno(deferred)
                );
            else if (*reported_deferred)
                REMOTE_EXEC_CPP_LOG(LOG_DEBUG, "event_loop", "event loop wake writes recovered");
            *reported_deferred = deferred;
        }
        return stop;
    }

    void finish_run() {
        std::lock_guard<std::mutex> lock(mutex);
        if (state == State::Open)
            state = State::StopRequested;
        wake_armed = false;
    }

    void detach_callbacks() {
        // Destroy callbacks while the loop state is still usable. Captured
        // objects may call remove() or cancel_timer() from their destructors.
        // Close timer admission before closing post admission; timer capture
        // destruction may post and those handoffs are detached below.
        timers->close();
        std::map<SOCKET, Entry> detached_fds;
        std::deque<std::function<void()>> detached_posted;
        {
            std::lock_guard<std::mutex> lock(mutex);
            state = State::Closed;
            wake_armed = false;
            detached_posted.swap(posted);
        }
        detached_fds.swap(fds);
        ready_events.clear();
        watched.store(0U);
        // Capture destruction may reenter remove/post, but the queue is closed
        // and the work mutex is not held.
        detached_fds.clear();
        detached_posted.clear();
    }
};

EventLoop::EventLoop(std::size_t capacity) : impl_(new Impl()) {
    if (capacity != 0U) {
        impl_->capacity = capacity;
    }

    int fds[2];
    if (posix_fd::create_cloexec_pipe(fds) != 0) {
        return;
    }
    if (!posix_fd::set_nonblocking(fds[0]) || !posix_fd::set_nonblocking(fds[1])) {
        posix_fd::close_ignoring_errors(fds[0]);
        posix_fd::close_ignoring_errors(fds[1]);
        return;
    }
    impl_->wake_read = fds[0];
    impl_->wake_write = fds[1];
    impl_->timers->set_wake([this]() {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->notify_locked();
    });
}

EventLoop::~EventLoop() {
    impl_->detach_callbacks();
    if (impl_->wake_read >= 0) {
        posix_fd::close_ignoring_errors(impl_->wake_read);
    }
    if (impl_->wake_write >= 0) {
        posix_fd::close_ignoring_errors(impl_->wake_write);
    }
}

bool EventLoop::valid() const {
    return impl_->wake_read >= 0 && impl_->wake_write >= 0;
}

std::size_t EventLoop::max_watched_sockets() {
    return MAX_WATCHED_SOCKETS;
}

std::size_t EventLoop::watched_socket_count() const {
    return impl_->watched.load();
}

bool EventLoop::add(
    SOCKET fd,
    int interest,
    const std::function<void(const SocketReadyEvents&)>& on_events
) {
    if (!valid() || fd < 0) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == Impl::State::Closed)
            return false;
    }
    if (impl_->fds.find(fd) != impl_->fds.end() || impl_->fds.size() >= impl_->capacity)
        return false;
    Impl::Entry entry;
    entry.interest = interest;
    entry.registration = impl_->next_registration++;
    entry.on_events = on_events;
    impl_->fds.emplace(fd, std::move(entry));
    impl_->watched.fetch_add(1U);
    impl_->watchers_dirty = true;
    return true;
}

bool EventLoop::set_interest(SOCKET fd, int interest) {
    std::map<SOCKET, Impl::Entry>::iterator it = impl_->fds.find(fd);
    if (it == impl_->fds.end()) {
        return false;
    }
    if (it->second.interest != interest) {
        if (!impl_->watchers_dirty && it->second.interest != 0 && interest != 0)
            impl_->poll_fds[it->second.watch_index].events = poll_events(interest);
        else
            impl_->watchers_dirty = true;
        it->second.interest = interest;
    }
    return true;
}

void EventLoop::remove(SOCKET fd) {
    const auto found = impl_->fds.find(fd);
    if (found == impl_->fds.end())
        return;
    // A last owning capture may remove this same registration from its
    // destructor. Detach it before mutating the catalog, then release it last.
    auto callback = std::move(found->second.on_events);
    impl_->fds.erase(found);
    impl_->watched.fetch_sub(1U);
    impl_->watchers_dirty = true;
}

void EventLoop::post(std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->state == Impl::State::Closed)
        return;
    impl_->posted.push_back(std::move(fn));
    impl_->notify_locked();
}

EventLoop::Timer EventLoop::add_timer(
    std::uint64_t deadline_ms,
    std::function<void(const TimerKey&)> fn
) {
    return impl_->timers->add(deadline_ms, std::move(fn));
}

void EventLoop::stop() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->state != Impl::State::Closed) {
        impl_->state = Impl::State::StopRequested;
        impl_->notify_locked();
    }
}

void EventLoop::run() {
    struct FinishRun {
        Impl* impl;
        ~FinishRun() { impl->finish_run(); }
    } finish{impl_.get()};
    std::vector<TimerKey> due_timers;
    int reported_deferred = 0;
    std::vector<std::function<void()>> posted;
    posted.reserve(64U);

    for (;;) {
        if (impl_->stopping(&reported_deferred))
            return;

        impl_->timers->collect_due(platform::monotonic_ms(), &due_timers);
        for (const auto& key : due_timers) {
            auto callback = impl_->timers->claim(key);
            if (callback)
                callback(key);
        }

        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            while (!impl_->posted.empty() && posted.size() < 64U) {
                posted.push_back(std::move(impl_->posted.front()));
                impl_->posted.pop_front();
            }
        }
        for (auto& callback : posted)
            callback();
        posted.clear();

        bool have_work;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->state != Impl::State::Open)
                return;
            have_work = !impl_->posted.empty();
            impl_->wake_armed = !have_work;
        }
        // Poll remains bounded even without timers, so a failed notification
        // cannot strand work or shutdown forever. Normal wakes are immediate.
        int timeout_ms = have_work ? 0 : MAX_POLL_TIMEOUT_MS;
        {
            std::uint64_t deadline;
            if (impl_->timers->next_deadline(&deadline)) {
                const std::uint64_t now = platform::monotonic_ms();
                if (deadline <= now) {
                    timeout_ms = 0;
                } else {
                    const std::uint64_t remaining = deadline - now;
                    timeout_ms = std::min(
                        timeout_ms,
                        static_cast<int>(std::min<std::uint64_t>(remaining, MAX_POLL_TIMEOUT_MS))
                    );
                }
            }
        }

        auto& poll_fds = impl_->poll_fds;
        auto& poll_sockets = impl_->poll_sockets;
        if (impl_->watchers_dirty) {
            poll_fds.clear();
            poll_sockets.clear();
            poll_fds.reserve(impl_->fds.size() + 1U);
            poll_sockets.reserve(impl_->fds.size());
            for (std::map<SOCKET, Impl::Entry>::iterator it = impl_->fds.begin();
                 it != impl_->fds.end();
                 ++it) {
                if (it->second.interest == 0) {
                    continue;
                }
                struct pollfd descriptor;
                descriptor.fd = it->first;
                descriptor.events = poll_events(it->second.interest);
                descriptor.revents = 0;
                it->second.watch_index = poll_fds.size();
                poll_fds.push_back(descriptor);
                poll_sockets.push_back(it->first);
            }

            struct pollfd wakeup;
            wakeup.fd = impl_->wake_read;
            wakeup.events = POLLIN;
            wakeup.revents = 0;
            poll_fds.push_back(wakeup);
            impl_->watchers_dirty = false;
        }

        const int ready = poll(poll_fds.data(), poll_fds.size(), timeout_ms);
        if (ready < 0) {
            const int error = errno;
            impl_->finish_wait(false);
            if (error == EINTR)
                continue;
            throw std::runtime_error("event loop poll: " + errno_error::message_from_errno(error));
        }
        const struct pollfd& wakeup_result = poll_fds.back();
        impl_->finish_wait(wakeup_result.revents != 0);
        if (impl_->stopping(&reported_deferred))
            return;
        if (ready == 0)
            continue;

        auto& callbacks = impl_->ready_events;
        callbacks.reserve(poll_sockets.size());
        for (std::size_t i = 0; i < poll_sockets.size(); ++i) {
            const short revents = poll_fds[i].revents;
            if (revents == 0) {
                continue;
            }
            std::map<SOCKET, Impl::Entry>::const_iterator it = impl_->fds.find(poll_sockets[i]);
            if (it == impl_->fds.end()) {
                continue;
            }
            SocketReadyEvents events;
            if ((revents & (POLLIN | POLLHUP)) != 0) {
                events.readable = true;
            }
            if ((revents & POLLOUT) != 0) {
                events.writable = true;
            }
            if ((revents & (POLLERR | POLLNVAL)) != 0) {
                events.exceptional = true;
            }
            if (events.readable || events.writable || events.exceptional) {
                callbacks.emplace_back(poll_sockets[i], it->second.registration, events);
            }
        }
        for (const auto& ready : callbacks) {
            const auto found = impl_->fds.find(ready.fd);
            if (found == impl_->fds.end() || found->second.registration != ready.registration)
                continue;
            const int interest = found->second.interest;
            SocketReadyEvents events = ready.events;
            events.readable = events.readable && (interest & IO_READ);
            events.writable = events.writable && (interest & IO_WRITE);
            events.exceptional = events.exceptional && interest != 0;
            if (!events.readable && !events.writable && !events.exceptional)
                continue;
            // Keep only the current callback alive through its own remove().
            const auto callback = found->second.on_events;
            callback(events);
        }
        callbacks.clear();
    }
}

#endif
