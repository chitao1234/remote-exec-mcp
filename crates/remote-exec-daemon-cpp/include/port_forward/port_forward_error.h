#pragma once

#include <stdexcept>
#include <string>

class PortForwardError : public std::runtime_error {
public:
    PortForwardError(const std::string& code, const std::string& message);

    const std::string& code() const;

private:
    std::string code_;
};
