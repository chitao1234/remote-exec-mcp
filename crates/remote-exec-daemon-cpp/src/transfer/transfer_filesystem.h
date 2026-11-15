#pragma once

#include <functional>
#include <string>
#include <vector>

#include "transfer/transfer_types.h"

namespace transfer_filesystem {

struct DirectoryEntry {
    std::string name;
    bool is_directory;
    bool is_regular_file;
    bool is_symlink;
};

bool is_absolute_path(const std::string& path);
bool path_exists(const std::string& path);
bool is_regular_file(const std::string& path);
bool is_regular_file_follow(const std::string& path);
bool is_directory(const std::string& path);
bool is_directory_follow(const std::string& path);
std::string join_path(const std::string& base, const std::string& child);
void make_directory_if_missing(const std::string& path);
std::vector<DirectoryEntry> list_directory_entries(
    const std::string& path,
    const std::function<void(const std::string&)>& before_append =
        std::function<void(const std::string&)>(),
    const TransferLimitConfig* limits = nullptr
);
void replace_existing_path(
    const std::string& path,
    const TransferPathAuthorizer& authorizer,
    const std::function<void(const std::string&)>& before_append =
        std::function<void(const std::string&)>(),
    const TransferLimitConfig* limits = nullptr
);
} // namespace transfer_filesystem
