#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "policy/path_policy.h"

namespace path_utils {

struct AbsolutePathPrefix {
    AbsolutePathPrefix() : start(0) {}

    std::string value;
    std::size_t start;
};

struct PathMetadata {
    PathMetadata()
        : exists(false), is_regular_file(false), is_directory(false), is_symlink(false), size(0),
          mode_bits(0), has_mode_bits(false) {}

    bool exists;
    bool is_regular_file;
    bool is_directory;
    bool is_symlink;
    std::uint64_t size;
    unsigned int mode_bits;
    bool has_mode_bits;
};

struct FileIdentity {
    FileIdentity() : valid(false), device(0ULL), file(0ULL) {}

    bool valid;
    unsigned long long device;
    unsigned long long file;
};

struct DirectoryEntryInfo {
    std::string name;
    bool is_directory;
    bool is_regular_file;
    bool is_symlink;
};

char native_separator();
// Detects the absolute prefix of a path: "/" for POSIX roots, "C:\" for
// Windows drive letters, and a complete server/share root for UNC paths.
// The path may be raw or
// normalized; separators are matched per `style`. Returns true and fills
// `prefix` when an absolute prefix is present, false otherwise.
bool parse_absolute_path_prefix(
    PathStyle style,
    const std::string& path,
    AbsolutePathPrefix* prefix
);
bool is_absolute_path(PathStyle style, const std::string& path);
// Native lexical components, without input aliases, filesystem lookups or
// dot-component normalization. Roots have neither a parent nor a leaf.
std::string parent_directory(PathStyle style, const std::string& path);
std::string leaf_name(PathStyle style, const std::string& path);
std::string parent_directory(const std::string& path);
std::string join_path(const std::string& base, const std::string& child);
void make_directory_if_missing(const std::string& path);
bool create_directory_exclusive(const std::string& path);
void create_parent_directories(const std::string& path);
FILE* open_file(const std::string& path, const char* mode);
// Create a binary read/write file without following an existing leaf. EEXIST
// distinguishes an occupied name from an I/O failure on supported CRTs.
FILE* open_file_exclusive(const std::string& path);
bool path_metadata(const std::string& path, PathMetadata* metadata);
bool path_metadata_no_follow(const std::string& path, PathMetadata* metadata);
// Wall-clock modification time in milliseconds since the Unix epoch.
bool modified_time_ms(const std::string& path, std::uint64_t* time);
bool file_identity(const std::string& path, FileIdentity* identity);
bool file_identity_no_follow(const std::string& path, FileIdentity* identity);
// Native lookup spelling for one existing leaf, without enumerating its parent.
// POSIX callers use their directory/identity cache when this is unavailable.
bool native_entry_name(const std::string& path, std::string* name);
bool remove_path(const std::string& path);
bool remove_directory(const std::string& path);
bool remove_tree(const std::string& path);
bool rename_path(const std::string& source, const std::string& destination);
bool set_path_mode(const std::string& path, unsigned int mode);
bool add_executable_bits(FILE* file);
bool read_symlink_target(const std::string& path, std::string* target);
bool create_symlink(const std::string& target, const std::string& path);
std::vector<DirectoryEntryInfo> read_directory_entries(
    const std::string& path,
    const std::function<void(const std::string&)>& before_append =
        std::function<void(const std::string&)>(),
    bool skip_missing = false
);

} // namespace path_utils
