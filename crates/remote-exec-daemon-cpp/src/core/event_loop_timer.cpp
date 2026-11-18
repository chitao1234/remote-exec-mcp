#include "core/event_loop_timer_queue.h"

EventLoop::Timer::~Timer() {
    cancel();
}

EventLoop::Timer::Timer(Timer&& other) noexcept
    : queue_(std::move(other.queue_)), key_(other.key_) {
    other.key_ = TimerKey();
}

EventLoop::Timer& EventLoop::Timer::operator=(Timer&& other) noexcept {
    if (this != &other) {
        cancel();
        queue_ = std::move(other.queue_);
        key_ = other.key_;
        other.key_ = TimerKey();
    }
    return *this;
}

bool EventLoop::Timer::cancel() {
    const TimerKey key = key_;
    key_ = TimerKey();
    const auto queue = queue_.lock();
    queue_.reset();
    return key.id != 0U && queue && queue->cancel(key);
}

bool EventLoop::Timer::consume(TimerKey fired) {
    if (key_.id == 0U || !(key_ == fired))
        return false;
    key_ = TimerKey();
    queue_.reset();
    return true;
}

EventLoop::Timer EventLoopTimerQueue::add(std::uint64_t deadline, Callback callback) {
    BasicLockGuard lock(mutex_);
    if (closed_)
        return {};
    const Key key(deadline, next_id_++);
    const bool earlier = pending_.empty() || key < pending_.begin()->first;
    pending_.emplace(key, std::move(callback));
    if (earlier && wake_ && runner_ != std::this_thread::get_id())
        wake_();
    return EventLoop::Timer(shared_from_this(), EventLoop::TimerKey(key.first, key.second));
}

bool EventLoopTimerQueue::cancel(EventLoop::TimerKey key) {
    Callback detached;
    {
        BasicLockGuard lock(mutex_);
        const auto found = pending_.find(Key(key.deadline, key.id));
        if (found == pending_.end())
            return false;
        const bool earliest = found == pending_.begin();
        detached.swap(found->second);
        pending_.erase(found);
        if (earliest && wake_ && runner_ != std::this_thread::get_id())
            wake_();
    }
    // Captures can cancel another timer or deregister loop-owned resources.
    return true;
}

void EventLoopTimerQueue::collect_due(std::uint64_t now, std::vector<EventLoop::TimerKey>* due) {
    due->clear();
    BasicLockGuard lock(mutex_);
    for (auto it = pending_.begin();
         it != pending_.end() && it->first.first <= now && due->size() < 64U;
         ++it)
        due->emplace_back(it->first.first, it->first.second);
}

EventLoopTimerQueue::Callback EventLoopTimerQueue::claim(EventLoop::TimerKey key) {
    Callback callback;
    {
        BasicLockGuard lock(mutex_);
        const auto found = pending_.find(Key(key.deadline, key.id));
        if (found != pending_.end()) {
            callback.swap(found->second);
            pending_.erase(found);
        }
    }
    return callback;
}

bool EventLoopTimerQueue::next_deadline(std::uint64_t* deadline) {
    BasicLockGuard lock(mutex_);
    if (pending_.empty())
        return false;
    *deadline = pending_.begin()->first.first;
    return true;
}

void EventLoopTimerQueue::set_wake(std::function<void()> wake) {
    BasicLockGuard lock(mutex_);
    wake_ = std::move(wake);
}

void EventLoopTimerQueue::set_runner() {
    BasicLockGuard lock(mutex_);
    runner_ = std::this_thread::get_id();
}

void EventLoopTimerQueue::close() {
    std::map<Key, Callback> detached;
    {
        BasicLockGuard lock(mutex_);
        closed_ = true;
        wake_ = {};
        detached.swap(pending_);
    }
}
