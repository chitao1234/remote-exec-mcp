#include "platform/platform_macro.h"
#include <condition_variable>
#include <cstdint>
#include <mutex>
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX

#include "core/exception_message.h"
#include "exec/posix_child_reaper.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <map>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "core/logging.h"
#include "platform/platform.h"
#include "platform/posix_eintr.h"
#include "platform/posix_fd.h"
#include "platform/posix_process.h"

namespace {
const unsigned long TERMINATE_GRACE_MS = 50UL;
volatile sig_atomic_t signal_pipe_write = -1;

void sigchld_handler(int) {
    const int saved_errno = errno;
    const int fd = signal_pipe_write;
    if (fd >= 0)
        posix_fd::write_signal_safe_wakeup_byte(fd);
    errno = saved_errno;
}

struct StopWork {
    enum class Phase : std::uint8_t { Requested, Grace, WaitingExit, Complete, Failed };
    Phase phase = Phase::Requested;
    std::uint64_t deadline = 0U;
    std::string failure;
};

struct ExitDelivery {
    std::vector<std::function<void(const ProcessExitResult&)>> observers;
};
} // namespace

struct PosixChildRecord {
    explicit PosixChildRecord(pid_t native_pid) : pid(native_pid) {}

    const pid_t pid;
    std::mutex mutex;
    std::condition_variable changed;
    std::shared_ptr<const ProcessExitResult> result;
    std::shared_ptr<StopWork> stop;
    std::vector<std::function<void(const ProcessExitResult&)>> observers;
    std::shared_ptr<ExitDelivery> delivery;
    std::exception_ptr delivery_failure;
};

namespace {

ProcessExitResult decode_status(int status) {
    ProcessExitResult result;
    if (WIFEXITED(status))
        result.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) {
        result.signal = WTERMSIG(status);
        result.exit_code = 128 + result.signal;
    } else
        result.failure = "waitpid returned a nonterminal child status";
    return result;
}

int signal_owned_group(pid_t pid, int signal) {
    if (posix_process::signal_process_group(pid, signal) == 0)
        return 0;
    if (errno != ESRCH)
        return -1;
    // Cancellation can beat the child's setsid/setpgid setup. Its root PID is
    // still owned and unreaped, so target it directly if no group exists yet.
    return posix_eintr::retry<int>([&]() { return ::kill(pid, signal); });
}

class ChildReaper {
public:
    ChildReaper() {
        int pipes[2];
        if (posix_fd::create_cloexec_pipe(pipes) != 0)
            throw std::runtime_error(errno_error::operation_failed("pipe(SIGCHLD)", errno));
        input_.reset(pipes[0]);
        output_.reset(pipes[1]);
        if (!posix_fd::set_nonblocking(input_.get()) || !posix_fd::set_nonblocking(output_.get()))
            throw std::runtime_error(
                errno_error::operation_failed("nonblocking SIGCHLD pipe", errno)
            );
        struct sigaction action;
        std::memset(&action, 0, sizeof(action));
        action.sa_handler = sigchld_handler;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART | SA_NOCLDSTOP;
        signal_pipe_write = output_.get();
        if (::sigaction(SIGCHLD, &action, &previous_handler_) != 0) {
            signal_pipe_write = -1;
            throw std::runtime_error(errno_error::operation_failed("sigaction(SIGCHLD)", errno));
        }
        try {
            worker_ = std::thread([this]() { run(); });
        } catch (...) {
            ::sigaction(SIGCHLD, &previous_handler_, nullptr);
            signal_pipe_write = -1;
            throw;
        }
    }

    ~ChildReaper() {
        stopping_.store(true);
        wake();
        worker_.join();
        ::sigaction(SIGCHLD, &previous_handler_, nullptr);
        signal_pipe_write = -1;
    }

    PosixChild add(pid_t pid) {
        if (pid <= 0)
            throw std::runtime_error("invalid POSIX child PID");
        const auto child = std::make_shared<PosixChildRecord>(pid);
        for (;;) {
            PosixChild previous;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto inserted = children_.insert(std::make_pair(pid, child));
                if (inserted.second)
                    break;
                previous = inserted.first->second;
            }
            {
                std::lock_guard<std::mutex> lock(previous->mutex);
                if (!previous->result)
                    throw std::runtime_error("POSIX child is already registered");
            }
            // The kernel can reuse the PID after waitpid, before the completed
            // record is erased from the registry. Replace only that same final
            // record; do not confuse its observers with the new native child.
            std::lock_guard<std::mutex> lock(mutex_);
            const auto found = children_.find(pid);
            if (found != children_.end() && found->second == previous)
                children_.erase(found);
        }
        // A child can exit before SIGCHLD installation or before registration.
        // Waking after insertion closes both windows without a periodic scan.
        wake();
        return child;
    }

    void wake() { posix_fd::write_signal_safe_wakeup_byte(output_.get()); }

private:
    int advance(const PosixChild& child) {
        std::shared_ptr<ExitDelivery> delivery;
        std::shared_ptr<const ProcessExitResult> completed;
        {
            std::lock_guard<std::mutex> lock(child->mutex);
            if (child->result)
                return -1;
            auto* stop = child->stop.get();
            int signal_error = 0;
            const char* signal_operation = nullptr;
            if (stop && stop->phase == StopWork::Phase::Requested) {
                if (signal_owned_group(child->pid, SIGTERM) != 0) {
                    signal_error = errno;
                    signal_operation = "killpg(SIGTERM)";
                } else {
                    stop->deadline = platform::monotonic_ms() + TERMINATE_GRACE_MS;
                    stop->phase = StopWork::Phase::Grace;
                }
            }
            if (stop && stop->phase == StopWork::Phase::Grace) {
                const auto now = platform::monotonic_ms();
                if (now < stop->deadline)
                    return static_cast<int>(stop->deadline - now);
                // The root has not been reaped during this accepted stop. Its
                // PID/PGID cannot be reused before the last group signal.
                if (signal_owned_group(child->pid, SIGKILL) != 0) {
                    signal_error = errno;
                    signal_operation = "killpg(SIGKILL)";
                } else
                    stop->phase = StopWork::Phase::WaitingExit;
            }
            int status = 0;
            const auto waited = posix_process::wait_pid(child->pid, &status, WNOHANG);
            if (waited == child->pid)
                completed = std::make_shared<const ProcessExitResult>(decode_status(status));
            else if (waited < 0) {
                const int native_code = errno;
                ProcessExitResult failure;
                failure.failure = errno_error::operation_failed("waitpid", native_code);
                failure.native_code = native_code;
                completed = std::make_shared<const ProcessExitResult>(std::move(failure));
            }
            if (completed) {
                child->result = completed;
                if (stop) {
                    stop->phase = completed->failure.empty() ? StopWork::Phase::Complete
                                                             : StopWork::Phase::Failed;
                    if (!completed->failure.empty())
                        stop->failure = completed->failure;
                }
                if (!child->observers.empty()) {
                    delivery = std::make_shared<ExitDelivery>();
                    delivery->observers.swap(child->observers);
                    child->delivery = delivery;
                }
                child->changed.notify_all();
            } else if (signal_operation) {
                // Darwin can reject a signal to a group whose leader is
                // already a zombie. Give the actual wait result priority.
                stop->failure = errno_error::operation_failed(signal_operation, signal_error);
                stop->phase = StopWork::Phase::Failed;
                child->changed.notify_all();
            }
        }
        if (completed) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto found = children_.find(child->pid);
                if (found != children_.end() && found->second == child)
                    children_.erase(found);
            }
            if (delivery) {
                // Source callbacks only hand the immutable result to their
                // owner. Never execute them under a registry or child lock.
                std::exception_ptr delivery_failure;
                for (const auto& observer : delivery->observers) {
                    try {
                        observer(*completed);
                    } catch (...) {
                        const auto failure = std::current_exception();
                        if (!delivery_failure)
                            delivery_failure = failure;
                        REMOTE_EXEC_CPP_LOG(
                            LOG_ERROR,
                            "posix_child_reaper",
                            "pid=" + std::to_string(child->pid)
                                + " exit observer failed: " + exception_message(failure)
                        );
                    }
                }
                std::lock_guard<std::mutex> lock(child->mutex);
                child->delivery_failure = delivery_failure;
                child->delivery.reset();
                child->changed.notify_all();
            }
        }
        return -1;
    }

    void run() {
        while (!stopping_.load()) {
            std::vector<PosixChild> children;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (const auto& item : children_)
                    children.push_back(item.second);
            }
            int timeout = -1;
            for (const auto& child : children) {
                const int next = advance(child);
                if (next >= 0 && (timeout < 0 || next < timeout))
                    timeout = next;
            }
            struct pollfd descriptor = {input_.get(), POLLIN, 0};
            const int ready = ::poll(&descriptor, 1U, timeout);
            if (ready > 0) {
                char bytes[128];
                while (posix_fd::read_retry(input_.get(), bytes, sizeof(bytes)) > 0) {
                }
            } else if (ready < 0 && errno != EINTR) {
                const int error = errno;
                REMOTE_EXEC_CPP_LOG(
                    LOG_ERROR,
                    "posix_child_reaper",
                    errno_error::operation_failed("poll", error)
                );
                return;
            }
        }
    }

    std::mutex mutex_;
    std::map<pid_t, PosixChild> children_;
    posix_fd::UniqueFd input_;
    posix_fd::UniqueFd output_;
    struct sigaction previous_handler_;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
};

ChildReaper& reaper() {
    static ChildReaper instance;
    return instance;
}

void require_result(const ProcessExitResult& result) {
    if (!result.failure.empty())
        throw std::runtime_error(result.failure);
}

} // namespace

PosixChild register_posix_child(pid_t pid) {
    return reaper().add(pid);
}

void prepare_posix_child_reaper() {
    (void)reaper();
}

bool poll_posix_child_exit(const PosixChild& child, ProcessExitResult* result) {
    std::lock_guard<std::mutex> lock(child->mutex);
    if (!child->result)
        return false;
    *result = *child->result;
    return true;
}

ProcessExitResult wait_posix_child_exit(const PosixChild& child) {
    std::unique_lock<std::mutex> lock(child->mutex);
    while (!child->result || child->delivery)
        child->changed.wait(lock);
    if (child->delivery_failure)
        std::rethrow_exception(child->delivery_failure);
    return *child->result;
}

void observe_posix_child_exit(
    const PosixChild& child,
    const std::function<void(const ProcessExitResult&)>& observer
) {
    std::shared_ptr<const ProcessExitResult> completed;
    {
        std::lock_guard<std::mutex> lock(child->mutex);
        completed = child->result;
        if (!completed)
            child->observers.push_back(observer);
    }
    if (completed)
        observer(*completed);
}

bool interrupt_posix_child(const PosixChild& child) {
    std::lock_guard<std::mutex> lock(child->mutex);
    return child->result || child->stop || signal_owned_group(child->pid, SIGINT) == 0;
}

void stop_posix_child(const PosixChild& child) {
    std::shared_ptr<StopWork> work;
    {
        std::unique_lock<std::mutex> lock(child->mutex);
        if (child->result) {
            while (child->delivery)
                child->changed.wait(lock);
            require_result(*child->result);
            return;
        }
        if (!child->stop || child->stop->phase == StopWork::Phase::Failed)
            child->stop.reset(new StopWork());
        work = child->stop;
    }
    reaper().wake();
    std::unique_lock<std::mutex> lock(child->mutex);
    while ((work->phase != StopWork::Phase::Complete && work->phase != StopWork::Phase::Failed)
           || child->delivery)
        child->changed.wait(lock);
    if (work->phase == StopWork::Phase::Failed)
        throw std::runtime_error(work->failure);
}

#endif
