#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "core/config.h"
#include "exec/exec_replay_log.h"
#include "platform/basic_mutex.h"

// Per-daemon root for session replay logs:
// <dir>/<daemon>/<instance>/<session>/output.log.
// The first exec session prepares the root and removes instance directories
// left by earlier daemon runs.
class ExecReplayRoot {
public:
    ExecReplayRoot(
        const ExecReplayConfig& config,
        const std::string& daemon_id,
        const std::string& instance_id
    );

    std::shared_ptr<ExecReplayLog> open(const std::string& session_id);

    const ExecReplayConfig& config() const { return config_; }
    const std::string& daemon_dir() const { return daemon_dir_; }
    const std::string& instance_id() const { return instance_id_; }

private:
    void prepare();

    ExecReplayConfig config_;
    std::string daemon_dir_;
    std::string instance_id_;
    BasicMutex mutex_;
    bool prepared_;
};
