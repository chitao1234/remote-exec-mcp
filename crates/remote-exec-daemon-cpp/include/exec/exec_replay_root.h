#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "core/config.h"
#include "exec/exec_replay_log.h"
#include "platform/basic_mutex.h"

// Full daemon identities select disjoint directories using 8.3 components.
// One short directory owns a process run; numbered .bin files belong to the
// individual capture owners. Replay is never restored after a daemon restart.
class ExecReplayRoot {
public:
    ExecReplayRoot(const ExecReplayConfig& config, const std::string& daemon_id);

    std::shared_ptr<ExecReplayLog> open();

    const ExecReplayConfig& config() const { return config_; }
    const std::string& daemon_dir() const { return daemon_dir_; }

private:
    void prepare();
    void cleanup_legacy();

    ExecReplayConfig config_;
    std::string daemon_id_;
    std::string daemon_dir_;
    std::string run_dir_;
    std::uint64_t next_file_;
    BasicMutex mutex_;
};
