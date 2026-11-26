#pragma once

#include <condition_variable>
#include <mutex>

#include <cstddef>
#include <deque>
#include <functional>
#include <thread>
#include <vector>

// Fixed worker pool for short blocking work (filesystem, archive, patch). Tasks
// must not join other tasks or block on a pool-owned resource.
class BlockingPool {
public:
    BlockingPool(std::size_t workers, std::size_t max_queue);
    ~BlockingPool();

    bool post(const std::function<void()>& task);
    // Final release of an already admitted resource, once per resource owner.
    // Bypasses new-work capacity and stays open while any worker remains.
    // False means all workers have exited; only quiescent shutdown cleanup may
    // release that resource synchronously at that point.
    bool post_cleanup(const std::function<void()>& task);
    bool accepting();
    void stop();
    // One-shot wakeup for work retained by its owner after queue admission fails.
    void when_available(const std::function<void()>& notify);

    BlockingPool(const BlockingPool&) = delete;
    BlockingPool& operator=(const BlockingPool&) = delete;

private:
    void worker_loop();

    std::mutex mutex_;
    std::condition_variable cond_;
    std::deque<std::function<void()>> tasks_;
    std::vector<std::function<void()>> available_;
    std::vector<std::thread> threads_;
    std::size_t max_queue_;
    bool stopping_;
    std::size_t live_workers_;
};
