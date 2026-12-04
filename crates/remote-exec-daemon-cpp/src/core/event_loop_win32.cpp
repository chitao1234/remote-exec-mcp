#include "platform/platform_macro.h"
#include <mutex>
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include "core/event_loop.h"
#include "core/event_loop_timer_queue.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

#include "core/logging.h"
#include "platform/platform.h"
#include "platform/win32_socket_compat.h"

namespace {

const int MAX_SELECT_TIMEOUT_MS = 60000;

struct ReadyEvent {
    ReadyEvent(SOCKET value, std::uint64_t identity, const SocketReadyEvents& ready)
        : fd(value), registration(identity), events(ready) {}
    SOCKET fd;
    std::uint64_t registration;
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
        Entry() : interest(0), watch_group(0U), registration(0U) {}
        int interest;
        std::size_t watch_group;
        std::uint64_t registration;
        std::function<void(const SocketReadyEvents&)> on_events;
    };

    Impl() : wake_read(INVALID_SOCKET), wake_write(INVALID_SOCKET), capacity(4096U) {}

    std::map<SOCKET, Entry> fds;
    std::atomic<std::size_t> watched{0U};
    std::deque<std::function<void()>> posted;
    std::shared_ptr<EventLoopTimerQueue> timers{new EventLoopTimerQueue()};
    std::mutex mutex;
    SOCKET wake_read;
    SOCKET wake_write;
    enum class State { Open, StopRequested, Closed };
    State state = State::Open;
    // Protected with posted/stop by mutex. Only a prepared native wait needs
    // notification; every native wake write runs under that same mutex.
    bool wake_armed = false;
    const char* wake_failure = nullptr;
    int wake_failure_error = 0;
    int deferred_wake_error = 0;
    std::size_t capacity;
    bool watchers_dirty = true;
    std::vector<SOCKET> active;
    std::vector<SelectGroup> groups;
    std::vector<ReadyEvent> ready_events;
    std::uint64_t next_registration = 1U;

    void notify_locked() {
        if (!wake_armed || wake_failure)
            return;
        const char byte = 1;
        const int sent = send(wake_write, &byte, 1, 0);
        if (sent == 1) {
            wake_armed = false;
            deferred_wake_error = 0;
            return;
        }
        const int error = sent == SOCKET_ERROR ? WSAGetLastError() : 0;
        if (error == WSAEWOULDBLOCK || error == WSAENOBUFS || error == WSAEINTR) {
            deferred_wake_error = error;
            return; // Work remains authoritative; this notification was not sent.
        }
        wake_failure = "event loop wake send failed or made no progress";
        wake_failure_error = error;
    }

    void finish_wait(bool wake_ready) {
        std::lock_guard<std::mutex> lock(mutex);
        wake_armed = false;
        if (!wake_ready)
            return;
        char buffer[256];
        for (;;) {
            const int count = recv(wake_read, buffer, sizeof(buffer), 0);
            if (count > 0)
                continue;
            const int error = count == SOCKET_ERROR ? WSAGetLastError() : 0;
            if (error == WSAEWOULDBLOCK)
                return;
            if (error == WSAEINTR)
                continue;
            if (!wake_failure) {
                wake_failure = count == 0 ? "event loop wake recv reached unexpected EOF"
                                          : "event loop wake recv failed";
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
                error ? socket_error_message(operation, error) : std::string(operation)
            );
        if (deferred != *reported_deferred) {
            if (deferred)
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "event_loop",
                    socket_error_message("event loop wake send deferred", deferred)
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
        REMOTE_EXEC_CPP_LOG(LOG_WARN, "event_loop", "could not set TCP_NODELAY on the wake socket");
    }

    impl_->wake_read = accepted;
    impl_->wake_write = connector;
    impl_->timers->set_wake([this]() {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->notify_locked();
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

        bool have_work;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->state != Impl::State::Open)
                return;
            have_work = !impl_->posted.empty();
            impl_->wake_armed = !have_work;
        }
        struct timeval timeout;
        struct timeval zero_timeout;
        zero_timeout.tv_sec = 0;
        zero_timeout.tv_usec = 0;
        // A failed notification must not require cancelling another thread's
        // select. This existing ceiling also applies when there are no timers.
        std::uint64_t wait_ms = MAX_SELECT_TIMEOUT_MS;
        {
            std::uint64_t deadline;
            if (impl_->timers->next_deadline(&deadline)) {
                const std::uint64_t now = platform::monotonic_ms();
                wait_ms = deadline <= now ? 0U : std::min(wait_ms, deadline - now);
            }
        }
        if (group_count > 1U)
            wait_ms = std::min<std::uint64_t>(wait_ms, MULTI_SELECT_WAIT_MS);
        if (have_work)
            wait_ms = 0U;
        timeout.tv_sec = static_cast<long>(wait_ms / 1000U);
        timeout.tv_usec = static_cast<long>((wait_ms % 1000U) * 1000U);

        bool wake_ready = false;
        for (std::size_t i = 0; i < groups.size(); ++i) {
            const int ready = select(
                0,
                &groups[i].read_fds,
                &groups[i].write_fds,
                &groups[i].except_fds,
                i == 0U ? &timeout : &zero_timeout
            );
            if (ready == SOCKET_ERROR) {
                const int error = WSAGetLastError();
                if (error == WSAEINTR) {
                    FD_ZERO(&groups[i].read_fds);
                    FD_ZERO(&groups[i].write_fds);
                    FD_ZERO(&groups[i].except_fds);
                    continue;
                }
                impl_->finish_wait(false);
                throw std::runtime_error(socket_error_message("event loop select", error));
            }
            if (ready > 0 && FD_ISSET(impl_->wake_read, &groups[i].read_fds)) {
                wake_ready = true;
            }
        }

        impl_->finish_wait(wake_ready);
        if (impl_->stopping(&reported_deferred))
            return;

        auto& callbacks = impl_->ready_events;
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
                callbacks.emplace_back(fd, it->second.registration, events);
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
            // The Win32 exceptional set tracks write readiness (not read
            // interest); a callback may have changed interest after select.
            events.exceptional = events.exceptional && (interest & IO_WRITE);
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
