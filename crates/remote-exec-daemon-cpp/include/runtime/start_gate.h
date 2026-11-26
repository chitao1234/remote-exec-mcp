#pragma once

#include <condition_variable>
#include <mutex>

// One-shot start gate: waiters block until release() (or cancel()) is called.
// release() unblocks waiters; cancel() additionally marks the gate cancelled
// so wait() reports false. Copying is disabled via the non-copyable mutex and
// condition variable members.
class StartGate {
public:
    StartGate() : released_(false), cancelled_(false) {}

    void release() {
        std::lock_guard<std::mutex> lock(mutex_);
        released_ = true;
        cond_.notify_all();
    }

    void cancel() {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        released_ = true;
        cond_.notify_all();
    }

    bool wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!released_) {
            cond_.wait(lock);
        }
        return !cancelled_;
    }

private:
    std::mutex mutex_;
    std::condition_variable cond_;
    bool released_;
    bool cancelled_;
};
