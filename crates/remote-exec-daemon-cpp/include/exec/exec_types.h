#pragma once

#include <cstdint>
#include <future>
#include <memory>

#include "platform/basic_mutex.h"
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// The batch and reader share one completion resource. Taking the producer
// token is the completion fact, so capture, cancellation, and shutdown can all
// release a blocked reader without a second flag or duplicate set_value().
class ExecCaptureAcceptance {
public:
    ExecCaptureAcceptance()
        : producer_(new std::promise<void>()), ready_(producer_->get_future().share()) {}
    void wait() const { ready_.wait(); }
    void accept() {
        std::unique_ptr<std::promise<void>> producer;
        {
            BasicLockGuard lock(mutex_);
            producer = std::move(producer_);
        }
        if (producer)
            producer->set_value();
    }

private:
    BasicMutex mutex_;
    std::unique_ptr<std::promise<void>> producer_;
    std::shared_future<void> ready_;
};

struct ExecSessionWarning {
    ExecSessionWarning() {}
    ExecSessionWarning(const std::string& code_value, const std::string& message_value)
        : code(code_value), message(message_value) {}

    std::string code;
    std::string message;
};

class UnknownSessionError : public std::runtime_error {
public:
    explicit UnknownSessionError(const std::string& message) : std::runtime_error(message) {}
};

class SessionLimitError : public std::runtime_error {
public:
    explicit SessionLimitError(const std::string& message) : std::runtime_error(message) {}
};

class StdinClosedError : public std::runtime_error {
public:
    explicit StdinClosedError(const std::string& message) : std::runtime_error(message) {}
};

class StdinWriteTimeoutError : public std::runtime_error {
public:
    explicit StdinWriteTimeoutError(const std::string& message) : std::runtime_error(message) {}
};
