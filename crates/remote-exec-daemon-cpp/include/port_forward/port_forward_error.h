#pragma once

#include <stdexcept>
#include <string>

#include "core/json_value.h"

class PortForwardError : public std::runtime_error {
public:
    PortForwardError(
        const std::string& code,
        const std::string& message,
        const Json& details = Json()
    );

    const std::string& code() const;
    const Json& details() const;

private:
    std::string code_;
    Json details_;
};
