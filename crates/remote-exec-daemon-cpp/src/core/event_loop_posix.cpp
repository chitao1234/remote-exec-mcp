#ifndef _WIN32

#include "core/event_loop.h"
#include "core/event_loop_timer_queue.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <deque>
#include <map>
#include <utility>
#include <vector>

#include <poll.h>

#include "core/logging.h"
#include "platform/basic_mutex.h"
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

struct ReadyCallback {
    ReadyCallback(
        const std::function<void(const SocketReadyEvents&)>& callback_value,
        const SocketReadyEvents& events_value
    )
        : callback(callback_value), events(events_value) {}

    std::function<void(const SocketReadyEvents&)> callback;
    SocketReadyEvents events;
};

} // namespace

struct EventLoop::Impl {
    struct Entry {
        Entry() : interest(0), watch_index(0U) {}
        int interest;
        std::size_t watch_index;
        std::function<void(const SocketReadyEvents&)> on_events;
    };

    Impl() : wake_read(-1), wake_write(-1), stop_requested(false), capacity(MAX_WATCHED_SOCKETS) {}

    std::map<SOCKET, Entry> fds;
    std::atomic<std::size_t> watched{0U};
    std::deque<std::function<void()>> posted;
    std::shared_ptr<EventLoopTimerQueue> timers{new EventLoopTimerQueue()};
    BasicMutex mutex;
    int wake_read;
    int wake_write;
    bool stop_requested;
    std::size_t capacity;
    bool watchers_dirty = true;
    std::vector<struct pollfd> poll_fds;
    std::vector<SOCKET> poll_sockets;
    std::vector<ReadyCallback> ready_callbacks;

    void detach_callbacks() {
        // Destroy callbacks while the loop state is still usable. Captured
        // objects may call remove() or cancel_timer() from their destructors.
        std::map<SOCKET, Entry> detached_fds;
        detached_fds.swap(fds);
        ready_callbacks.clear();
        watched.store(0U);
        std::deque<std::function<void()>> detached_posted;
        detached_posted.swap(posted);
        timers->close();
        detached_fds.clear();
        detached_posted.clear();
        // Drop anything posted while those callbacks were being destroyed.
        std::deque<std::function<void()>> posted_during_detach;
        posted_during_detach.swap(posted);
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
        const char byte = 1;
        (void)posix_fd::write_retry(impl_->wake_write, &byte, 1);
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
    if (impl_->fds.find(fd) == impl_->fds.end() && impl_->fds.size() >= impl_->capacity) {
        return false;
    }
    if (impl_->fds.find(fd) == impl_->fds.end())
        impl_->watched.fetch_add(1U);
    Impl::Entry& entry = impl_->fds[fd];
    entry.interest = interest;
    entry.on_events = on_events;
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
    if (impl_->fds.erase(fd) != 0U) {
        impl_->watched.fetch_sub(1U);
        impl_->watchers_dirty = true;
    }
}

void EventLoop::post(const std::function<void()>& fn) {
    {
        BasicLockGuard lock(impl_->mutex);
        impl_->posted.push_back(fn);
    }
    if (impl_->wake_write >= 0) {
        const char byte = 1;
        (void)posix_fd::write_retry(impl_->wake_write, &byte, 1);
    }
}

EventLoop::Timer EventLoop::add_timer(std::uint64_t deadline_ms, std::function<void(TimerKey)> fn) {
    return impl_->timers->add(deadline_ms, std::move(fn));
}

void EventLoop::stop() {
    {
        BasicLockGuard lock(impl_->mutex);
        impl_->stop_requested = true;
    }
    if (impl_->wake_write >= 0) {
        const char byte = 1;
        (void)posix_fd::write_retry(impl_->wake_write, &byte, 1);
    }
}

void EventLoop::run() {
    impl_->timers->set_runner();
    std::vector<TimerKey> due_timers;

    for (;;) {
        {
            BasicLockGuard lock(impl_->mutex);
            if (impl_->stop_requested) {
                return;
            }
        }

        impl_->timers->collect_due(platform::monotonic_ms(), &due_timers);
        for (const auto key : due_timers) {
            auto callback = impl_->timers->claim(key);
            if (callback)
                callback(key);
        }

        std::deque<std::function<void()>> posted;
        {
            BasicLockGuard lock(impl_->mutex);
            posted.swap(impl_->posted);
        }
        for (std::deque<std::function<void()>>::iterator it = posted.begin(); it != posted.end();
             ++it) {
            (*it)();
        }
        posted.clear();

        int timeout_ms = -1;
        {
            std::uint64_t deadline;
            if (impl_->timers->next_deadline(&deadline)) {
                const std::uint64_t now = platform::monotonic_ms();
                if (deadline <= now) {
                    timeout_ms = 0;
                } else {
                    const std::uint64_t remaining = deadline - now;
                    timeout_ms = remaining > static_cast<std::uint64_t>(MAX_POLL_TIMEOUT_MS)
                                     ? MAX_POLL_TIMEOUT_MS
                                     : static_cast<int>(remaining);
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
            if (errno == EINTR) {
                continue;
            }
            log_message(
                LOG_ERROR,
                "event_loop",
                std::string("poll failed: ") + errno_error::message_from_errno(errno)
            );
            return;
        }
        if (ready == 0) {
            continue;
        }

        struct pollfd& wakeup_result = poll_fds.back();
        if (wakeup_result.revents != 0) {
            char buffer[256];
            while (posix_fd::read_retry(impl_->wake_read, buffer, sizeof(buffer)) > 0) {
            }
        }

        auto& callbacks = impl_->ready_callbacks;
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
                callbacks.push_back(ReadyCallback(it->second.on_events, events));
            }
        }
        for (std::size_t i = 0; i < callbacks.size(); ++i) {
            callbacks[i].callback(callbacks[i].events);
        }
        callbacks.clear();
    }
}

#endif
