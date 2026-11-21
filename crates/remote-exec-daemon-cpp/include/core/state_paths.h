#pragma once

#include <string>

struct DaemonConfig;

// State directory derived from explicit config or the stable daemon id.
std::string daemon_state_dir(const DaemonConfig& config);
