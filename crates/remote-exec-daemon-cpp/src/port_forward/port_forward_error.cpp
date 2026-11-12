#include "port_forward/port_forward_error.h"

PortForwardError::PortForwardError(const std::string& code, const std::string& message)
    : std::runtime_error(message), code_(code) {
}

const std::string& PortForwardError::code() const {
    return code_;
}
