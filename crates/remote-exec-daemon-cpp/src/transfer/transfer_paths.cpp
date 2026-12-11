#include "transfer_paths.h"

#include "policy/filesystem_sandbox.h"
#include "rpc/rpc_failures.h"

namespace transfer_stream {

void transfer_path_limit(const TransferLimitConfig& limits, const std::string& path) {
    if (path.size() > limits.max_path_bytes)
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferLimitExceeded,
            "transfer path exceeds transfer_limits.max_path_bytes",
            "limit_resource",
            "max_path_bytes"
        );
}

void DestinationNames::admit_metadata(const std::string& name) {
    if (metadata_entries >= limits.max_entries)
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferLimitExceeded,
            "transfer directory metadata exceeds transfer_limits.max_entries",
            "limit_resource",
            "max_entries"
        );
    transfer_path_limit(limits, name);
    ++metadata_entries;
}

std::string DestinationNames::actual(const std::string& path) {
    const std::string parent = path_utils::parent_directory(path);
    std::string name = path_utils::leaf_name(path);
    if (parent.empty() || name.empty())
        return name;
    Directory& directory = directories[parent];
    const auto cached = directory.lookups.find(name);
    if (cached != directory.lookups.end())
        return cached->second;
    return lookup(directory, path, parent, name);
}

void DestinationNames::remember(const std::string& path) {
    const std::string parent = path_utils::parent_directory(path);
    const std::string name = path_utils::leaf_name(path);
    Directory& directory = directories[parent];
    remember_entry(directory, path, parent, name);
}

std::string entry_location(const std::string& path) {
    const std::string leaf = path_utils::leaf_name(path);
    const std::string parent = path_utils::parent_directory(path);
    if (leaf.empty() || leaf == "." || leaf == ".." || parent.empty()) {
        return actual_components(canonicalize_for_sandbox(path));
    }
    const std::string canonical_parent = actual_components(canonicalize_for_sandbox(parent));
    return native_leaf_location(canonical_parent, leaf);
}

} // namespace transfer_stream
