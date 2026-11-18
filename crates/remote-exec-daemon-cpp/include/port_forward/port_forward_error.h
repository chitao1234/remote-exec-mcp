#pragma once

#include <stdexcept>
#include <string>

#include "generated/wire_types.h"

class PortForwardError : public std::runtime_error {
public:
    PortForwardError(
        const std::string& code,
        const std::string& message,
        const remote_exec::wire::Optional<remote_exec::wire::SystemContext>& system = {}
    );

    const std::string& code() const;
    const remote_exec::wire::Optional<remote_exec::wire::SystemContext>& system() const;

private:
    std::string code_;
    remote_exec::wire::Optional<remote_exec::wire::SystemContext> system_;
};
