#include "transfer_paths.h"

#include <cctype>

#include "rpc/rpc_failures.h"

namespace transfer_stream {

void validate_native_component(const std::string& part) {
    if (part.find_first_of("\\<>:\"|?*") != std::string::npos
        || (!part.empty() && (part.back() == '.' || part.back() == ' '))) {
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferDestinationUnsupported,
            "transfer path component cannot be represented on Windows: `" + part + "`"
        );
    }
    for (const unsigned char ch : part) {
        if (ch < 32U)
            throw TransferFailure(
                remote_exec::contract::RpcErrorCode::TransferDestinationUnsupported,
                "transfer path component contains a Windows control character"
            );
    }
    std::string stem = part.substr(0U, part.find('.'));
    for (char& ch : stem)
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL"
        || (stem.size() == 4U && (stem.substr(0U, 3U) == "COM" || stem.substr(0U, 3U) == "LPT")
            && stem[3] >= '1' && stem[3] <= '9')) {
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::TransferDestinationUnsupported,
            "transfer path component is a reserved Windows device name"
        );
    }
}

std::string actual_components(const std::string& path) {
    path_utils::AbsolutePathPrefix prefix;
    if (!path_utils::parse_absolute_path_prefix(path, &prefix))
        throw TransferFailure(
            remote_exec::contract::RpcErrorCode::BadRequest,
            "transfer root path is not absolute"
        );
    std::string result = prefix.value;
    if (result.size() >= 2U && result[1] == ':')
        result[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(result[0])));
    std::size_t begin = prefix.start;
    for (std::size_t i = begin; i <= path.size(); ++i) {
        if (i != path.size() && !path_utils::is_separator(path[i]))
            continue;
        const std::string part = path.substr(begin, i - begin);
        begin = i + 1U;
        if (!part.empty()) {
            std::string actual;
            const std::string probe = path_utils::join_path(result, part);
            result = path_utils::join_path(
                result,
                path_utils::native_entry_name(probe, &actual) ? actual : part
            );
        }
    }
    return result;
}

std::string native_leaf_location(const std::string& canonical_parent, const std::string& leaf) {
    const std::string probe = path_utils::join_path(canonical_parent, leaf);
    std::string actual;
    return path_utils::join_path(
        canonical_parent,
        path_utils::native_entry_name(probe, &actual) ? actual : leaf
    );
}

std::string DestinationNames::lookup(
    Directory& directory,
    const std::string& path,
    const std::string&,
    const std::string& name
) {
    std::string native;
    if (path_utils::native_entry_name(path, &native)) {
        admit_metadata(name);
        directory.lookups[name] = native;
        return native;
    }
    // Missing spellings are not cached: creating another alias may make
    // this exact spelling resolve to it on the next lookup.
    return name;
}

void DestinationNames::remember_entry(
    Directory& directory,
    const std::string& path,
    const std::string&,
    const std::string& name
) {
    std::string native;
    if (path_utils::native_entry_name(path, &native)) {
        if (directory.lookups.count(name) == 0U)
            admit_metadata(name);
        directory.lookups[name] = native;
    }
}

} // namespace transfer_stream
