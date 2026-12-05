#include "transfer_paths.h"

#include "policy/filesystem_sandbox.h"
#include "rpc/rpc_failures.h"

namespace transfer_stream {

void validate_native_component(const std::string&) {
}

std::string actual_components(const std::string& path) {
    return path;
}

std::string native_leaf_location(const std::string& canonical_parent, const std::string& leaf) {
    std::string probe = path_utils::join_path(canonical_parent, leaf);
    path_utils::PathMetadata metadata;
    if (path_utils::path_metadata_no_follow(probe, &metadata) && !metadata.is_symlink)
        return canonicalize_for_sandbox(probe);
    return probe;
}

void DestinationNames::index_name(
    Directory& directory,
    const std::string& parent,
    const std::string& name
) {
    const auto previous = directory.by_name.find(name);
    if (previous != directory.by_name.end()) {
        directory.identities[previous->second].erase(name);
        directory.by_name.erase(previous);
    }
    path_utils::FileIdentity identity;
    if (path_utils::file_identity_no_follow(path_utils::join_path(parent, name), &identity)) {
        const Identity key(identity.device, identity.file);
        directory.identities[key].insert(name);
        directory.by_name[name] = key;
    }
}

std::string DestinationNames::lookup(
    Directory& directory,
    const std::string& path,
    const std::string& parent,
    const std::string& name
) {
    path_utils::FileIdentity identity;
    if (!path_utils::file_identity_no_follow(path, &identity))
        return name;
    if (!directory.loaded) {
        const auto entries = path_utils::read_directory_entries(
            parent,
            [this, &directory](const std::string& entry) {
                if (directory.names.count(entry) == 0U)
                    admit_metadata(entry);
            },
            true
        );
        for (std::size_t i = 0; i < entries.size(); ++i)
            directory.names.insert(entries[i].name);
        directory.loaded = true;
    }
    if (directory.names.count(name) != 0U) {
        directory.lookups[name] = name;
        return name;
    }
    if (!directory.indexed) {
        for (const auto& entry : directory.names)
            index_name(directory, parent, entry);
        directory.indexed = true;
    }
    const auto found = directory.identities.find(Identity(identity.device, identity.file));
    if (found == directory.identities.end() || found->second.empty()) {
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferDestinationExists,
            "destination entry spelling changed during transfer"
        );
    }
    if (found->second.size() != 1U) {
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferDestinationExists,
            "destination alias has ambiguous hardlink names"
        );
    }
    const std::string native = *found->second.begin();
    directory.lookups[name] = native;
    return native;
}

void DestinationNames::remember_entry(
    Directory& directory,
    const std::string&,
    const std::string& parent,
    const std::string& name
) {
    if (directory.names.count(name) == 0U)
        admit_metadata(name);
    directory.names.insert(name);
    directory.lookups[name] = name;
    if (directory.indexed)
        index_name(directory, parent, name);
}

} // namespace transfer_stream
