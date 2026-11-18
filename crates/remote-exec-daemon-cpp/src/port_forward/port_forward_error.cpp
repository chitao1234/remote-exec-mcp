#include "port_forward/port_forward_error.h"

PortForwardError::PortForwardError(
    const std::string& code,
    const std::string& message,
    const remote_exec::wire::Optional<remote_exec::wire::SystemContext>& system
)
    : std::runtime_error(message), code_(code), system_(system) {
}

const std::string& PortForwardError::code() const {
    return code_;
}

const remote_exec::wire::Optional<remote_exec::wire::SystemContext>& PortForwardError::
    system() const {
    return system_;
}
