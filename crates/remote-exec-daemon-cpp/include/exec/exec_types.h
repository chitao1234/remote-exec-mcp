#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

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
