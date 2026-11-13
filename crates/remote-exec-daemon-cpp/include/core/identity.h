#pragma once

#include <string>

#include "core/config.h"

// Resolve the stable daemon principal for this installation. Explicitly
// configured ids must match persisted state; missing or corrupt state fails
// closed instead of silently assigning a new principal.
std::string load_or_initialize_daemon_identity(DaemonConfig* config);

// Stable identity file path derived from the configured state directory.
std::string daemon_identity_state_dir(const DaemonConfig& config);
