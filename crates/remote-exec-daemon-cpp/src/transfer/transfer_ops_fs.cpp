#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include "platform/path_utils.h"
#include "rpc/rpc_failures.h"
#include "transfer_filesystem.h"

namespace transfer_filesystem {

bool is_absolute_path(const std::string& path) {
    return path_utils::is_absolute_path(path);
}

namespace {

static const std::size_t MAX_REMOVE_DEPTH = 256;

void authorize_existing_path_recursive(
    const std::string& path,
    const TransferPathAuthorizer& authorizer,
    std::size_t depth,
    const std::function<void(const std::string&)>& before_append,
    const TransferLimitConfig* limits
) {
    if (!authorizer || !path_exists(path)) {
        return;
    }
    if (depth > MAX_REMOVE_DEPTH) {
        throw std::runtime_error(
            "authorize_existing_path exceeded maximum depth of " + std::to_string(MAX_REMOVE_DEPTH)
        );
    }

    authorizer(path);
    if (is_directory(path)) {
        const std::vector<DirectoryEntry> entries =
            list_directory_entries(path, before_append, limits);
        for (std::size_t i = 0; i < entries.size(); ++i) {
            authorize_existing_path_recursive(
                join_path(path, entries[i].name),
                authorizer,
                depth + 1,
                before_append,
                limits
            );
        }
    }
}

void remove_existing_path_recursive(
    const std::string& path,
    std::size_t depth,
    const std::function<void(const std::string&)>& before_append,
    const TransferLimitConfig* limits
) {
    if (depth > MAX_REMOVE_DEPTH) {
        throw std::runtime_error(
            "remove_existing_path exceeded maximum depth of " + std::to_string(MAX_REMOVE_DEPTH)
        );
    }

    if (!path_exists(path)) {
        return;
    }

    if (is_directory(path)) {
        const std::vector<DirectoryEntry> entries =
            list_directory_entries(path, before_append, limits);
        for (std::size_t i = 0; i < entries.size(); ++i) {
            remove_existing_path_recursive(
                join_path(path, entries[i].name),
                depth + 1,
                before_append,
                limits
            );
        }
        if (!path_utils::remove_directory(path)) {
            const int native_code = errno;
            throw TransferFailure(
                file_io_error_code(
                    native_code,
                    remote_exec::contract::RpcErrorCode::FileWriteFailed
                ),
                "unable to remove existing directory"
            )
                .with_path(path)
                .with_fact("phase", "destination_remove")
                .with_errno(native_code);
        }
        return;
    }

    if (!path_utils::remove_path(path)) {
        const int native_code = errno;
        throw TransferFailure(
            file_io_error_code(native_code, remote_exec::contract::RpcErrorCode::FileWriteFailed),
            "unable to remove existing file"
        )
            .with_path(path)
            .with_fact("phase", "destination_remove")
            .with_errno(native_code);
    }
}

void remove_existing_path(
    const std::string& path,
    const std::function<void(const std::string&)>& before_append,
    const TransferLimitConfig* limits
) {
    remove_existing_path_recursive(path, 0, before_append, limits);
}

} // namespace

bool path_exists(const std::string& path) {
    path_utils::PathMetadata metadata;
    return path_utils::path_metadata_no_follow(path, &metadata);
}

bool is_directory(const std::string& path) {
    path_utils::PathMetadata metadata;
    return path_utils::path_metadata_no_follow(path, &metadata) && metadata.is_directory;
}

std::string join_path(const std::string& base, const std::string& child) {
    return path_utils::join_path(base, child);
}

void make_directory_if_missing(const std::string& path) {
    if (path.empty() || is_directory(path)) {
        return;
    }
    path_utils::make_directory_if_missing(path);
}

std::vector<DirectoryEntry> list_directory_entries(
    const std::string& path,
    const std::function<void(const std::string&)>& before_append,
    const TransferLimitConfig* limits
) {
    std::vector<DirectoryEntry> entries;
    std::uint64_t count = 0U;
    const std::vector<path_utils::DirectoryEntryInfo> platform_entries =
        path_utils::read_directory_entries(path, [&](const std::string& name) {
            if (before_append)
                before_append(name);
            if (limits != nullptr) {
                if (count >= limits->max_entries)
                    throw TransferFailure(
                        remote_exec::contract::RpcErrorCode::TransferLimitExceeded,
                        "transfer directory metadata exceeds transfer_limits.max_entries",
                        "limit_resource",
                        "max_entries"
                    );
                if (name.size() > limits->max_path_bytes)
                    throw TransferFailure(
                        remote_exec::contract::RpcErrorCode::TransferLimitExceeded,
                        "transfer directory name exceeds transfer_limits.max_path_bytes",
                        "limit_resource",
                        "max_path_bytes"
                    );
                ++count;
            }
        });
    for (std::size_t i = 0; i < platform_entries.size(); ++i) {
        const path_utils::DirectoryEntryInfo& entry = platform_entries[i];
        entries.push_back(
            DirectoryEntry{entry.name, entry.is_directory, entry.is_regular_file, entry.is_symlink}
        );
    }

    std::sort(
        entries.begin(),
        entries.end(),
        [](const DirectoryEntry& left, const DirectoryEntry& right) {
            return left.name < right.name;
        }
    );
    return entries;
}

void replace_existing_path(
    const std::string& path,
    const TransferPathAuthorizer& authorizer,
    const std::function<void(const std::string&)>& before_append,
    const TransferLimitConfig* limits
) {
    if (!path_exists(path)) {
        return;
    }
    authorize_existing_path_recursive(path, authorizer, 0, before_append, limits);
    remove_existing_path(path, before_append, limits);
}

} // namespace transfer_filesystem
