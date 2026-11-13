#include "port_forward/port_forward_error.h"

PortForwardError::PortForwardError(
    const std::string& code,
    const std::string& message,
    const Json& details
)
    : std::runtime_error(message), code_(code), details_(details) {
}

const std::string& PortForwardError::code() const {
    return code_;
}

const Json& PortForwardError::details() const {
    return details_;
}
