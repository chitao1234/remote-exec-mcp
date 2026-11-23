#ifdef _WIN32

#include "core/event_loop.h"
#include "core/event_loop_timer_queue.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <utility>
#include <vector>

#include "core/logging.h"
#include "platform/basic_mutex.h"
#include "platform/platform.h"
#include "platform/win32_socket_compat.h"

namespace {

const int MAX_SELECT_TIMEOUT_MS = 60000;

struct ReadyCallback {
    ReadyCallback(
        const std::function<void(const SocketReadyEvents&)>& callback_value,
        const SocketReadyEvents& events_value
    )
        : callback(callback_value), events(events_value) {}

    std::function<void(const SocketReadyEvents&)> callback;
    SocketReadyEvents events;
};

bool set_socket_nonblocking_option(SOCKET socket, bool enabled) {
    u_long mode = enabled ? 1UL : 0UL;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
}

// A select() set can watch at most FD_SETSIZE sockets. Large loops split
// their sockets across several sets; the first set blocks for the common
// timeout and the rest are polled without waiting, so one loop thread can
// still own more sockets than a single fd_set allows.
const unsigned long MULTI_SELECT_WAIT_MS = 20UL;

std::size_t app_sockets_per_select_group() {
    return static_cast<std::size_t>(FD_SETSIZE) - 1U;
}

std::size_t select_group_count(std::size_t app_sockets) {
    const std::size_t per_group = app_sockets_per_select_group();
    if (per_group == 0U) {
        return 1U;
    }
    return app_sockets == 0U ? 1U : (app_sockets + per_group - 1U) / per_group;
}

struct SelectGroup {
    SelectGroup() : read_master(), write_master(), read_fds(), write_fds(), except_fds() {
        FD_ZERO(&read_master);
        FD_ZERO(&write_master);
        FD_ZERO(&read_fds);
        FD_ZERO(&write_fds);
        FD_ZERO(&except_fds);
    }

    fd_set read_master;
    fd_set write_master;
    fd_set read_fds;
    fd_set write_fds;
    fd_set except_fds;
    std::vector<SOCKET> watched;
};

} // namespace

struct EventLoop::Impl {
    struct Entry {
        Entry() : interest(0), watch_group(0U) {}
        int interest;
        std::size_t watch_group;
        std::function<void(const SocketReadyEvents&)> on_events;
    };

    Impl()
        : wake_read(INVALID_SOCKET), wake_write(INVALID_SOCKET), stop_requested(false),
          capacity(4096U) {}

    std::map<SOCKET, Entry> fds;
    std::atomic<std::size_t> watched{0U};
    std::deque<std::function<void()>> posted;
    std::shared_ptr<EventLoopTimerQueue> timers{new EventLoopTimerQueue()};
    BasicMutex mutex;
    SOCKET wake_read;
    SOCKET wake_write;
    bool stop_requested;
    std::size_t capacity;
    bool watchers_dirty = true;
    std::vector<SOCKET> active;
    std::vector<SelectGroup> groups;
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

    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        return;
    }

    sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;

    if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0
        || listen(listener, 1) != 0) {
        closesocket(listener);
        return;
    }

    int address_len = sizeof(address);
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_len) != 0) {
        closesocket(listener);
        return;
    }

    SOCKET connector = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (connector == INVALID_SOCKET) {
        closesocket(listener);
        return;
    }
    if (connect(connector, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        closesocket(connector);
        closesocket(listener);
        return;
    }

    SOCKET accepted = accept(listener, nullptr, nullptr);
    closesocket(listener);
    if (accepted == INVALID_SOCKET) {
        closesocket(connector);
        return;
    }

    if (!set_socket_nonblocking_option(accepted, true)
        || !set_socket_nonblocking_option(connector, true)) {
        closesocket(accepted);
        closesocket(connector);
        return;
    }

    // Each byte can wake a worker completion or an earlier timer. Nagle
    // can hold it behind a delayed ACK for the preceding wake on Win9x.
    if (set_socket_nodelay(connector) != 0) {
        log_message(LOG_WARN, "event_loop", "could not set TCP_NODELAY on the wake socket");
    }

    impl_->wake_read = accepted;
    impl_->wake_write = connector;
    impl_->timers->set_wake([this]() {
        const char byte = 1;
        (void)send(impl_->wake_write, &byte, 1, 0);
    });
}

EventLoop::~EventLoop() {
    impl_->detach_callbacks();
    if (impl_->wake_read != INVALID_SOCKET) {
        closesocket(impl_->wake_read);
    }
    if (impl_->wake_write != INVALID_SOCKET) {
        closesocket(impl_->wake_write);
    }
}

bool EventLoop::valid() const {
    return impl_->wake_read != INVALID_SOCKET && impl_->wake_write != INVALID_SOCKET;
}

std::size_t EventLoop::max_watched_sockets() {
    return 4096U;
}

std::size_t EventLoop::watched_socket_count() const {
    return impl_->watched.load();
}

bool EventLoop::add(
    SOCKET fd,
    int interest,
    const std::function<void(const SocketReadyEvents&)>& on_events
) {
    if (!valid() || fd == INVALID_SOCKET) {
        return false;
    }
    std::map<SOCKET, Impl::Entry>::iterator existing = impl_->fds.find(fd);
    if (existing == impl_->fds.end() && impl_->fds.size() >= impl_->capacity) {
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
        if (!impl_->watchers_dirty && it->second.interest != 0 && interest != 0) {
            auto& group = impl_->groups[it->second.watch_group];
            if ((interest & IO_READ) != 0)
                FD_SET(fd, &group.read_master);
            else
                FD_CLR(fd, &group.read_master);
            if ((interest & IO_WRITE) != 0)
                FD_SET(fd, &group.write_master);
            else
                FD_CLR(fd, &group.write_master);
        } else {
            impl_->watchers_dirty = true;
        }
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
    if (impl_->wake_write != INVALID_SOCKET) {
        const char byte = 1;
        (void)send(impl_->wake_write, &byte, 1, 0);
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
    if (impl_->wake_write != INVALID_SOCKET) {
        const char byte = 1;
        (void)send(impl_->wake_write, &byte, 1, 0);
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

        auto& active = impl_->active;
        auto& groups = impl_->groups;
        if (impl_->watchers_dirty) {
            active.clear();
            active.reserve(impl_->fds.size());
            for (std::map<SOCKET, Impl::Entry>::const_iterator it = impl_->fds.begin();
                 it != impl_->fds.end();
                 ++it) {
                if (it->second.interest != 0) {
                    active.push_back(it->first);
                }
            }

            const std::size_t per_group = app_sockets_per_select_group();
            const std::size_t group_count = select_group_count(active.size());
            groups.resize(group_count);
            for (std::size_t i = 0; i < groups.size(); ++i) {
                FD_ZERO(&groups[i].read_master);
                FD_ZERO(&groups[i].write_master);
                groups[i].watched.clear();
                if (i == 0U) {
                    // Only group 0 blocks; it carries the wake socket. The other
                    // groups are polled without waiting after it returns.
                    FD_SET(impl_->wake_read, &groups[0].read_master);
                }
                groups[i].watched.reserve(
                    i + 1U == groups.size() ? active.size() - i * per_group : per_group
                );
            }
            for (std::size_t i = 0; i < active.size(); ++i) {
                const std::size_t group = std::min(i / per_group, groups.size() - 1U);
                Impl::Entry& entry = impl_->fds.find(active[i])->second;
                entry.watch_group = group;
                if ((entry.interest & IO_READ) != 0) {
                    FD_SET(active[i], &groups[group].read_master);
                }
                if ((entry.interest & IO_WRITE) != 0) {
                    FD_SET(active[i], &groups[group].write_master);
                }
                groups[group].watched.push_back(active[i]);
            }
            impl_->watchers_dirty = false;
        }
        const auto group_count = groups.size();
        for (auto& group : groups) {
            // select overwrites its inputs; only the fixed-size working sets
            // need restoring when watcher membership and interests are stable.
            group.read_fds = group.read_master;
            group.write_fds = group.write_master;
            // Failed nonblocking connects become exceptional, not writable.
            // Their owner wakes on WRITE and collects the actual SO_ERROR.
            group.except_fds = group.write_master;
        }

        struct timeval timeout;
        struct timeval zero_timeout;
        zero_timeout.tv_sec = 0;
        zero_timeout.tv_usec = 0;
        std::uint64_t wait_ms = 0U;
        bool have_timeout = false;
        {
            std::uint64_t deadline;
            if (impl_->timers->next_deadline(&deadline)) {
                const std::uint64_t now = platform::monotonic_ms();
                wait_ms = deadline <= now ? 0U : deadline - now;
                have_timeout = true;
            }
        }
        if (group_count > 1U) {
            wait_ms = have_timeout ? std::min<std::uint64_t>(wait_ms, MULTI_SELECT_WAIT_MS)
                                   : static_cast<std::uint64_t>(MULTI_SELECT_WAIT_MS);
            have_timeout = true;
        } else if (have_timeout) {
            wait_ms =
                std::min<std::uint64_t>(wait_ms, static_cast<std::uint64_t>(MAX_SELECT_TIMEOUT_MS));
        }
        struct timeval* timeout_ptr = nullptr;
        if (have_timeout) {
            timeout.tv_sec = static_cast<long>(wait_ms / 1000U);
            timeout.tv_usec = static_cast<long>((wait_ms % 1000U) * 1000U);
            timeout_ptr = &timeout;
        }

        bool wake_ready = false;
        for (std::size_t i = 0; i < groups.size(); ++i) {
            const int ready = select(
                0,
                &groups[i].read_fds,
                &groups[i].write_fds,
                &groups[i].except_fds,
                i == 0U ? timeout_ptr : &zero_timeout
            );
            if (ready == SOCKET_ERROR) {
                const int error = WSAGetLastError();
                if (error == WSAEINTR) {
                    FD_ZERO(&groups[i].read_fds);
                    FD_ZERO(&groups[i].write_fds);
                    FD_ZERO(&groups[i].except_fds);
                    continue;
                }
                log_message(
                    LOG_ERROR,
                    "event_loop",
                    std::string("select failed with WSA error ") + std::to_string(error)
                );
                return;
            }
            if (ready > 0 && FD_ISSET(impl_->wake_read, &groups[i].read_fds)) {
                wake_ready = true;
            }
        }

        if (wake_ready) {
            char buffer[256];
            while (recv(impl_->wake_read, buffer, sizeof(buffer), 0) > 0) {
            }
        }

        auto& callbacks = impl_->ready_callbacks;
        callbacks.reserve(active.size());
        for (std::size_t group = 0; group < groups.size(); ++group) {
            for (std::size_t i = 0; i < groups[group].watched.size(); ++i) {
                const SOCKET fd = groups[group].watched[i];
                SocketReadyEvents events;
                if (FD_ISSET(fd, &groups[group].read_fds)) {
                    events.readable = true;
                }
                if (FD_ISSET(fd, &groups[group].write_fds)) {
                    events.writable = true;
                }
                if (FD_ISSET(fd, &groups[group].except_fds)) {
                    events.exceptional = true;
                }
                if (!events.readable && !events.writable && !events.exceptional) {
                    continue;
                }
                std::map<SOCKET, Impl::Entry>::const_iterator it = impl_->fds.find(fd);
                if (it == impl_->fds.end()) {
                    continue;
                }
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
