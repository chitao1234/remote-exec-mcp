#include "port_forward/port_forward_error.h"

PortForwardError::PortForwardError(
    remote_exec::contract::RpcErrorCode code,
    const std::string& message,
    const remote_exec::wire::Optional<remote_exec::wire::SystemContext>& system
)
    : std::runtime_error(message), code_(code), system_(system) {
}

remote_exec::contract::RpcErrorCode PortForwardError::code() const {
    return code_;
}

const remote_exec::wire::Optional<remote_exec::wire::SystemContext>& PortForwardError::
    system() const {
    return system_;
}
