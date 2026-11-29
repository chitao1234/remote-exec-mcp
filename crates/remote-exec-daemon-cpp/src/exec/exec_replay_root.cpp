#include "exec/exec_replay_root.h"
#include <mutex>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#include "core/logging.h"
#include "core/uuid.h"
#include "platform/path_utils.h"
#include "platform/platform.h"

namespace {

std::string daemon_directory(const std::string& root, const std::string& id) {
    std::string hex;
    bool uuid = id.size() == 36U;
    for (std::size_t i = 0U; uuid && i < id.size(); ++i) {
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            uuid = id[i] == '-';
        } else {
            const char byte = id[i];
            uuid = (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
            hex.push_back(byte);
        }
    }
    if (!uuid) {
        const char digits[] = "0123456789abcdef";
        hex.clear();
        for (const unsigned char byte : id) {
            hex.push_back(digits[byte >> 4U]);
            hex.push_back(digits[byte & 15U]);
        }
    }
    std::string path = path_utils::join_path(root, uuid ? "u" : "x");
    for (std::size_t i = 0U; i < hex.size(); i += 8U)
        path = path_utils::join_path(path, hex.substr(i, 8U));
    // A terminal component keeps arbitrary identities with common encoded
    // prefixes out of each other's restart-cleanup subtree.
    if (!uuid)
        path = path_utils::join_path(path, "r");
    return path;
}

std::string short_name(std::uint32_t value) {
    char name[9];
    std::snprintf(name, sizeof(name), "%08lx", static_cast<unsigned long>(value));
    return name;
}

void remove_old_run(const std::string& path) {
    try {
        if (!path_utils::remove_tree(path)) {
            const int code = errno;
            REMOTE_EXEC_CPP_LOG(
                LOG_WARN,
                "exec_cleanup",
                errno_error::operation_failed(
                    "remove old exec replay directory `" + path + "`",
                    code
                )
            );
        }
    } catch (const std::exception& error) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "exec_cleanup",
            "remove old exec replay directory " + path + ": " + error.what()
        );
    }
}

} // namespace

ExecReplayRoot::ExecReplayRoot(const ExecReplayConfig& config, const std::string& daemon_id)
    : config_(config), daemon_id_(daemon_id), daemon_dir_(daemon_directory(config.dir, daemon_id)),
      run_dir_(), next_file_(0U), mutex_() {
}

std::shared_ptr<ExecReplayLog> ExecReplayRoot::open() {
    ExecReplayLog::validate_window(config_.window_bytes);
    if (config_.storage == ExecReplayStorage::Memory)
        return std::make_shared<ExecReplayLog>(config_.window_bytes);
    std::lock_guard<std::mutex> lock(mutex_);
    prepare();
    while (next_file_ <= std::numeric_limits<std::uint32_t>::max()) {
        const auto path = path_utils::join_path(
            run_dir_,
            short_name(static_cast<std::uint32_t>(next_file_++)) + ".bin"
        );
        ScopedFile file(path_utils::open_file_exclusive(path));
        if (!file.valid() && errno == EEXIST)
            continue;
        if (!file.valid()) {
            const int error = errno;
            throw std::runtime_error(
                errno_error::operation_failed("create exec replay `" + path + "`", error)
                + " (errno " + std::to_string(error) + ")"
            );
        }
        return std::make_shared<ExecReplayLog>(path, config_.window_bytes, std::move(file));
    }
    throw std::runtime_error("replay file namespace is exhausted");
}

void ExecReplayRoot::cleanup_legacy() {
    // Only exact canonical UUID spellings were injective in the old layout.
    if (daemon_id_.size() != 36U)
        return;
    for (std::size_t i = 0U; i < daemon_id_.size(); ++i) {
        const char byte = daemon_id_[i];
        const bool separator = i == 8U || i == 13U || i == 18U || i == 23U;
        if (separator ? byte != '-'
                      : !((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f')))
            return;
    }
    std::vector<std::string> roots(1U, config_.dir);
    if (config_.dir == default_exec_replay_config().dir)
        roots.push_back(
            path_utils::join_path(path_utils::parent_directory(config_.dir), "exec-replay")
        );
    for (const auto& root : roots) {
        const auto old = path_utils::join_path(root, daemon_id_);
        path_utils::PathMetadata metadata;
        if (!path_utils::path_metadata_no_follow(old, &metadata)) {
            if (errno == ENOENT)
                continue;
            const int error = errno;
            REMOTE_EXEC_CPP_LOG(
                LOG_WARN,
                "exec_cleanup",
                errno_error::operation_failed(
                    "inspect old exec replay directory `" + old + "`",
                    error
                )
            );
            continue;
        }
        if (metadata.is_directory && !metadata.is_symlink)
            remove_old_run(old);
    }
}

void ExecReplayRoot::prepare() {
    if (!run_dir_.empty())
        return;
    path_utils::create_parent_directories(path_utils::join_path(daemon_dir_, "prepare"));
    path_utils::set_path_mode(daemon_dir_, 0700U);
    const auto candidate = static_cast<std::uint32_t>(
        std::strtoul(generate_uuid().substr(0U, 8U).c_str(), nullptr, 16)
    );
    auto slot = candidate;
    std::string run;
    for (;;) {
        run = path_utils::join_path(daemon_dir_, short_name(slot));
        if (path_utils::create_directory_exclusive(run))
            break;
        if (errno != EEXIST) {
            const int error = errno;
            throw std::runtime_error(
                errno_error::operation_failed("create exec replay run `" + run + "`", error)
            );
        }
        ++slot;
        if (slot == candidate)
            throw std::runtime_error("replay run namespace is exhausted");
    }
    path_utils::set_path_mode(run, 0700U);
    run_dir_ = run;
    cleanup_legacy();
    std::vector<path_utils::DirectoryEntryInfo> entries;
    try {
        entries = path_utils::read_directory_entries(daemon_dir_);
    } catch (const std::exception& error) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "exec_cleanup",
            "list old exec replay runs in " + daemon_dir_ + ": " + error.what()
        );
        return;
    }
    for (const auto& entry : entries) {
        const auto path = path_utils::join_path(daemon_dir_, entry.name);
        std::string observed = entry.name;
        for (char& byte : observed) {
            if (byte >= 'A' && byte <= 'F')
                byte = static_cast<char>(byte - 'A' + 'a');
        }
        if (observed == short_name(slot) || !entry.is_directory || entry.is_symlink)
            continue;
        remove_old_run(path);
    }
}
