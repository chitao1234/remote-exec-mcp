#include "core/blocking_pool.h"
#include <mutex>

#include <exception>
#include <string>
#include <utility>

#include "core/exception_message.h"
#include "core/logging.h"

namespace {
void notify_available(const std::vector<std::function<void()>>& callbacks) {
    for (const auto& notify : callbacks) {
        try {
            notify();
        } catch (...) {
            // This is an infrastructure fallback, not completion of the
            // retained operation. Keep notifying independent owners.
            REMOTE_EXEC_CPP_LOG(
                LOG_ERROR,
                "blocking_pool",
                "availability notification failed: " + exception_message(std::current_exception())
            );
        }
    }
}
} // namespace

BlockingPool::BlockingPool(std::size_t workers, std::size_t max_queue)
    : max_queue_(max_queue == 0U ? 1U : max_queue), stopping_(false), live_workers_(0U) {
    if (workers == 0U) {
        workers = 1U;
    }
    threads_.reserve(workers);
    try {
        for (std::size_t i = 0; i < workers; ++i) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++live_workers_;
            }
            try {
                threads_.push_back(std::thread(&BlockingPool::worker_loop, this));
            } catch (...) {
                std::lock_guard<std::mutex> lock(mutex_);
                --live_workers_;
                throw;
            }
        }
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        cond_.notify_all();
        for (std::size_t i = 0; i < threads_.size(); ++i) {
            if (threads_[i].joinable()) {
                threads_[i].join();
            }
        }
        throw;
    }
}

BlockingPool::~BlockingPool() {
    stop();
}

bool BlockingPool::post(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || tasks_.size() >= max_queue_) {
            return false;
        }
        tasks_.push_back(std::move(task));
    }
    cond_.notify_one();
    return true;
}

bool BlockingPool::post_cleanup(const std::function<void()>& task) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (live_workers_ == 0U)
            return false;
        tasks_.push_back(task);
    }
    cond_.notify_one();
    return true;
}

bool BlockingPool::accepting() {
    std::lock_guard<std::mutex> lock(mutex_);
    return !stopping_;
}

void BlockingPool::when_available(const std::function<void()>& notify) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!stopping_ && tasks_.size() >= max_queue_) {
            available_.push_back(notify);
            return;
        }
    }
    notify();
}

void BlockingPool::stop() {
    std::vector<std::function<void()>> available;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            return;
        }
        stopping_ = true;
        available.swap(available_);
    }
    notify_available(available);
    cond_.notify_all();
    for (std::size_t i = 0; i < threads_.size(); ++i) {
        if (threads_[i].joinable()) {
            threads_[i].join();
        }
    }
    threads_.clear();
}

void BlockingPool::worker_loop() {
    for (;;) {
        std::function<void()> task;
        std::vector<std::function<void()>> available;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            while (!stopping_ && tasks_.empty()) {
                cond_.wait(lock);
            }
            if (tasks_.empty()) {
                --live_workers_;
                return;
            }
            task = std::move(tasks_.front());
            tasks_.pop_front();
            available.swap(available_);
        }

        notify_available(available);
        try {
            task();
        } catch (...) {
            REMOTE_EXEC_CPP_LOG(
                LOG_ERROR,
                "blocking_pool",
                "task escaped its completion boundary: "
                    + exception_message(std::current_exception())
            );
        }
    }
}
