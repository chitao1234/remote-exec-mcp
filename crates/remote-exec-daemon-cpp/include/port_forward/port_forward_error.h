#pragma once

#include <stdexcept>
#include <string>

#include "generated/contract.h"
#include "generated/wire_types.h"

class PortForwardError : public std::runtime_error {
public:
    PortForwardError(
        remote_exec::contract::RpcErrorCode code,
        const std::string& message,
        const remote_exec::wire::Optional<remote_exec::wire::SystemContext>& system = {}
    );

    remote_exec::contract::RpcErrorCode code() const;
    const remote_exec::wire::Optional<remote_exec::wire::SystemContext>& system() const;

private:
    remote_exec::contract::RpcErrorCode code_;
    remote_exec::wire::Optional<remote_exec::wire::SystemContext> system_;
};
