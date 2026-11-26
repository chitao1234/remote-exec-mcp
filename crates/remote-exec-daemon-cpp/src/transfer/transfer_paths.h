#pragma once
#include "platform/platform_macro.h"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "core/config.h"
#include "platform/path_utils.h"

namespace transfer_stream {

// Resolve native spelling once per directory. POSIX aliases are matched by
// no-follow identity; exact hardlink names remain distinct directory entries.
struct DestinationNames {
    explicit DestinationNames(const TransferLimitConfig& value)
        : directories(), limits(value), metadata_entries(0U) {}

    std::string actual(const std::string& path);
    void remember(const std::string& path);

private:
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    using Identity = std::pair<unsigned long long, unsigned long long>;
#endif
    struct Directory {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
        bool loaded = false;
        bool indexed = false;
        std::set<std::string> names;
        std::map<Identity, std::set<std::string>> identities;
        std::map<std::string, Identity> by_name;
#endif
        std::map<std::string, std::string> lookups;
    };
    std::map<std::string, Directory> directories;
    TransferLimitConfig limits;
    std::uint64_t metadata_entries;

    void admit_metadata(const std::string& name);
    std::string lookup(
        Directory& directory,
        const std::string& path,
        const std::string& parent,
        const std::string& name
    );
    void remember_entry(
        Directory& directory,
        const std::string& path,
        const std::string& parent,
        const std::string& name
    );
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    void index_name(Directory& directory, const std::string& parent, const std::string& name);
#endif
};

void transfer_path_limit(const TransferLimitConfig& limits, const std::string& path);
void validate_native_component(const std::string& part);
std::string actual_components(const std::string& path);
std::string entry_location(const std::string& path);
std::string native_leaf_location(const std::string& parent, const std::string& leaf);

} // namespace transfer_stream
