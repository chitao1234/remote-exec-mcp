#include "transfer/transfer_stream.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <utility>

#include "core/stdio_retry.h"
#include "platform/path_utils.h"
#include "policy/path_authority.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"
#include "rpc/transfer_request_utils.h"
#include "transfer_filesystem.h"
#include "transfer_glob.h"

namespace transfer_stream {

static bool native_separator(PathPolicy policy, char value) {
    return value == '/' || (policy.style == PATH_STYLE_WINDOWS && value == '\\');
}

// Resolve native spelling once per directory. POSIX aliases are matched by
// no-follow identity; exact hardlink names remain distinct directory entries.
struct DestinationNames {
    typedef std::pair<unsigned long long, unsigned long long> Identity;
    struct Directory {
        Directory() : loaded(false), indexed(false), names(), identities(), by_name(), lookups() {}
        bool loaded;
        bool indexed;
        std::set<std::string> names;
        std::map<Identity, std::set<std::string>> identities;
        std::map<std::string, Identity> by_name;
        std::map<std::string, std::string> lookups;
    };
    std::map<std::string, Directory> directories;

    static std::string parent(const std::string& path) {
        const PathPolicy policy = host_path_policy();
        path_utils::AbsolutePathPrefix prefix;
        const bool absolute = path_utils::parse_absolute_path_prefix(policy.style, path, &prefix);
        std::size_t end = path.size();
        while (end > prefix.start && native_separator(policy, path[end - 1U]))
            --end;
        std::size_t slash = end;
        while (slash > 0U && !native_separator(policy, path[slash - 1U]))
            --slash;
        if (slash == 0U)
            return std::string();
        if (absolute && slash <= prefix.start)
            return prefix.value;
        return path.substr(0U, slash - 1U);
    }
    static std::string leaf(const std::string& path) {
        std::string name;
        (void)basename_for_policy(host_path_policy(), path, &name);
        return name;
    }
    void index_name(Directory& directory, const std::string& parent, const std::string& name) {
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
    std::string actual(const std::string& path) {
        const std::string parent = DestinationNames::parent(path);
        const std::string name = leaf(path);
        if (parent.empty() || name.empty())
            return name;
        Directory& directory = directories[parent];
        const auto cached = directory.lookups.find(name);
        if (cached != directory.lookups.end())
            return cached->second;
#ifdef _WIN32
        std::string native;
        if (path_utils::native_entry_name(path, &native)) {
            directory.lookups[name] = native;
            return native;
        }
        // Missing spellings are not cached: creating another alias may make
        // this exact spelling resolve to it on the next lookup.
        return name;
#else
        path_utils::FileIdentity identity;
        if (!path_utils::file_identity_no_follow(path, &identity))
            return name;
        if (!directory.loaded) {
            const auto entries = path_utils::read_directory_entries(parent);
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
                TransferRpcCode::DestinationExists,
                "destination entry spelling changed during transfer"
            );
        }
        if (found->second.size() != 1U) {
            throw TransferFailure(
                TransferRpcCode::DestinationExists,
                "destination alias has ambiguous hardlink names"
            );
        }
        const std::string native = *found->second.begin();
        directory.lookups[name] = native;
        return native;
#endif
    }
    void remember(const std::string& path) {
        const std::string parent = DestinationNames::parent(path);
        const std::string name = leaf(path);
        Directory& directory = directories[parent];
#ifdef _WIN32
        std::string native;
        if (path_utils::native_entry_name(path, &native))
            directory.lookups[name] = native;
#else
        directory.names.insert(name);
        directory.lookups[name] = name;
        if (directory.indexed)
            index_name(directory, parent, name);
#endif
    }
};

namespace {

const std::size_t EXPORT_CHUNK_BYTES = 64U * 1024U;

void check_stop(const std::shared_ptr<StopSignal>& stop) {
    if (stop && stop->stopped()) {
        throw TransferFailure(TransferRpcCode::TransferFailed, "transfer cancelled");
    }
}

std::string basename_of(const std::string& path) {
    std::string trimmed = path;
    while (!trimmed.empty()
           && (trimmed[trimmed.size() - 1] == '/' || trimmed[trimmed.size() - 1] == '\\')) {
        trimmed.erase(trimmed.size() - 1);
    }
    const std::size_t slash = trimmed.find_last_of("/\\");
    if (slash == std::string::npos) {
        return trimmed;
    }
    return trimmed.substr(slash + 1);
}

std::string parent_of(const std::string& path) {
    return DestinationNames::parent(path);
}

bool path_exists_no_follow(const std::string& path) {
    path_utils::PathMetadata metadata;
    return path_utils::path_metadata_no_follow(path, &metadata);
}

bool is_directory_no_follow(const std::string& path) {
    path_utils::PathMetadata metadata;
    return path_utils::path_metadata_no_follow(path, &metadata) && metadata.is_directory;
}

std::string normalize_relative(const std::string& rel, const std::string& name) {
    if (rel.empty()) {
        return name;
    }
    return rel + "/" + name;
}

std::string trim_relative(const std::string& value) {
    std::string result;
    std::size_t index = 0U;
    while (index < value.size()) {
        std::size_t end = index;
        while (end < value.size() && value[end] != '/' && value[end] != '\\') {
            ++end;
        }
        const std::string part = value.substr(index, end - index);
        if (!part.empty() && part != ".") {
            if (part == "..") {
                throw TransferFailure(
                    TransferRpcCode::TransferFailed,
                    "transfer entry path escapes its root"
                );
            }
            if (!result.empty()) {
                result.push_back('/');
            }
            result += part;
        }
        index = end + 1U;
    }
    return result;
}

void warn(
    std::vector<TransferWarning>* warnings,
    const std::string& code,
    const std::string& message
) {
    if (warnings != nullptr) {
        TransferWarning warning;
        warning.code = code;
        warning.message = message;
        warnings->push_back(warning);
    }
}

void add_skipped_unsupported(std::vector<TransferWarning>* warnings, const std::string& display) {
    warn(
        warnings,
        "transfer_skipped_unsupported_entry",
        "Skipped unsupported transfer source entry `" + display + "`."
    );
}

void add_skipped_symlink(std::vector<TransferWarning>* warnings, const std::string& display) {
    warn(
        warnings,
        "transfer_skipped_symlink",
        "Skipped symlink transfer source entry `" + display + "`."
    );
}

void fill_file_entry(
    remote_exec::wire::EntryStart* entry,
    const std::string& rel,
    const path_utils::PathMetadata& metadata
) {
    entry->rel_path = rel;
    entry->kind = remote_exec::wire::EntryKind::File;
    entry->size = metadata.size;
    if (metadata.has_mode_bits) {
        entry->mode.has = true;
        entry->mode.value = metadata.mode_bits;
    }
}

void fill_directory_entry(remote_exec::wire::EntryStart* entry, const std::string& rel) {
    entry->rel_path = rel;
    entry->kind = remote_exec::wire::EntryKind::Directory;
    entry->size = 0U;
}

void fill_symlink_entry(
    remote_exec::wire::EntryStart* entry,
    const std::string& rel,
    const std::string& target
) {
    entry->rel_path = rel;
    entry->kind = remote_exec::wire::EntryKind::Symlink;
    entry->size = 0U;
    entry->symlink_target.has = true;
    entry->symlink_target.value = target;
}

remote_exec::wire::RootKind root_kind(
    const std::string& path,
    const path_utils::PathMetadata& metadata,
    TransferSymlinkMode symlink_mode
) {
    if (metadata.is_symlink) {
        if (symlink_mode == TransferSymlinkMode::Preserve) {
            return remote_exec::wire::RootKind::Symlink;
        }
        if (symlink_mode == TransferSymlinkMode::Skip) {
            throw TransferFailure(
                TransferRpcCode::SourceUnsupported,
                "transfer source contains skipped symlink `" + path + "`"
            );
        }
        path_utils::PathMetadata followed;
        if (path_utils::path_metadata(path, &followed)) {
            if (followed.is_directory) {
                return remote_exec::wire::RootKind::Directory;
            }
            if (followed.is_regular_file) {
                return remote_exec::wire::RootKind::File;
            }
        }
        throw TransferFailure(
            TransferRpcCode::SourceUnsupported,
            "transfer source symlink target `" + path + "` is not a regular file or directory"
        );
    }
    if (metadata.is_directory) {
        return remote_exec::wire::RootKind::Directory;
    }
    if (metadata.is_regular_file) {
        return remote_exec::wire::RootKind::File;
    }
    throw TransferFailure(
        TransferRpcCode::SourceUnsupported,
        "transfer source path `" + path + "` is not a regular file or directory"
    );
}

std::string path_key(const std::string& rel) {
    return trim_relative(rel);
}

std::vector<remote_exec::wire::TransferWarning> to_wire_warnings(
    const std::vector<TransferWarning>& warnings
) {
    std::vector<remote_exec::wire::TransferWarning> result;
    result.reserve(warnings.size());
    for (std::size_t i = 0U; i < warnings.size(); ++i) {
        remote_exec::wire::TransferWarning warning;
        warning.code = warnings[i].code;
        warning.message = warnings[i].message;
        result.push_back(warning);
    }
    return result;
}

std::string actual_components(const std::string& path, DestinationNames& names) {
    const PathPolicy policy = host_path_policy();
    path_utils::AbsolutePathPrefix prefix;
    if (!path_utils::parse_absolute_path_prefix(policy.style, path, &prefix)) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer root path is not absolute");
    }
    std::string result = prefix.value;
#ifdef _WIN32
    if (result.size() >= 2U && result[1] == ':')
        result[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(result[0])));
#endif
    std::size_t begin = prefix.start;
    for (std::size_t i = begin; i <= path.size(); ++i) {
        if (i != path.size() && !native_separator(policy, path[i]))
            continue;
        const std::string part = path.substr(begin, i - begin);
        begin = i + 1U;
        if (part.empty())
            continue;
        const std::string probe = path_utils::join_path(result, part);
        result = path_utils::join_path(result, names.actual(probe));
    }
    return result;
}

std::string entry_location(const std::string& path, DestinationNames& names) {
    const std::string leaf = DestinationNames::leaf(path);
    const std::string parent = parent_of(path);
    if (leaf.empty() || leaf == "." || leaf == ".." || parent.empty()) {
        return actual_components(canonicalize_for_sandbox(path), names);
    }
    const std::string canonical_parent = actual_components(canonicalize_for_sandbox(parent), names);
    const std::string probe = path_utils::join_path(canonical_parent, leaf);
    return path_utils::join_path(canonical_parent, names.actual(probe));
}

bool contains_path(const std::string& parent, const std::string& child) {
    if (parent == child)
        return true;
    if (child.size() <= parent.size() || child.compare(0U, parent.size(), parent) != 0)
        return false;
    const PathPolicy policy = host_path_policy();
    return native_separator(policy, parent[parent.size() - 1U])
           || native_separator(policy, child[parent.size()]);
}

bool paths_overlap(const std::string& left, const std::string& right) {
    return contains_path(left, right) || contains_path(right, left);
}

void authorize_destination(
    const PathResolutionContext& paths,
    const std::string& path,
    std::map<std::string, std::string>* parents
) {
    if (sandbox_is_unrestricted(paths.active_sandbox, SANDBOX_WRITE))
        return;
    const std::string parent = parent_of(path);
    const std::string leaf = DestinationNames::leaf(path);
    if (parent.empty() || leaf.empty() || leaf == "." || leaf == "..") {
        authorize_path(paths.active_sandbox, SANDBOX_WRITE, path);
        return;
    }
    auto found = parents->find(parent);
    if (found == parents->end())
        found = parents->insert(std::make_pair(parent, canonicalize_for_sandbox(parent))).first;
    authorize_canonical_path(
        paths.active_sandbox,
        SANDBOX_WRITE,
        path_utils::join_path(found->second, leaf)
    );
}

} // namespace

PreparedExport prepare_export(
    const DaemonConfig& config,
    const PathResolutionContext& paths,
    const std::string& source_endpoint_id,
    const remote_exec::wire::ExportOpen& open,
    const std::shared_ptr<StopSignal>& stop
) {
    check_stop(stop);
    if (open.compression != remote_exec::wire::TransferCompression::None) {
        throw TransferFailure(
            TransferRpcCode::CompressionUnsupported,
            "this daemon does not support transfer compression"
        );
    }
    if (open.sources.empty()) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer has no source roots");
    }
    PreparedExport result;
    result.limits = config.transfer_limits;
    result.stop = stop;
    result.source_endpoint_id = source_endpoint_id;
    result.symlink_mode = static_cast<TransferSymlinkMode>(open.symlink_mode);
    result.exclude = open.exclude;
    if (paths.active_sandbox != nullptr) {
        const PathAuthority authority(paths);
        const std::shared_ptr<std::map<std::string, std::string>> auth_cache =
            std::make_shared<std::map<std::string, std::string>>();
        result.authorizer = [authority, auth_cache, stop](const std::string& path) {
            check_stop(stop);
            (void)authority.resolve_cached_from("", path, SANDBOX_READ, auth_cache.get());
        };
    }
    DestinationNames names;
    for (std::size_t i = 0U; i < open.sources.size(); ++i) {
        check_stop(stop);
        const std::string source =
            resolve_authorized_transfer_path(paths, open.sources[i], SANDBOX_READ);
        path_utils::PathMetadata metadata;
        if (!path_utils::path_metadata_no_follow(source, &metadata) || !metadata.exists) {
            throw TransferFailure(
                TransferRpcCode::SourceMissing,
                "transfer source path `" + source + "` does not exist"
            );
        }
        const remote_exec::wire::RootKind kind = root_kind(source, metadata, result.symlink_mode);
        remote_exec::wire::Root root;
        root.name = basename_of(source);
        root.kind = kind;
        root.source_path.has = true;
        root.source_path.value = kind == remote_exec::wire::RootKind::Symlink
                                     ? entry_location(source, names)
                                     : actual_components(canonicalize_for_sandbox(source), names);
        result.roots.push_back(root);
        ExportRoot prepared;
        prepared.path = source;
        prepared.name = root.name;
        prepared.kind = kind;
        result.prepared.push_back(prepared);
    }
    return result;
}

struct ExportDirectoryFrame {
    ExportDirectoryFrame(
        std::string path_value,
        std::string rel_value,
        std::vector<transfer_filesystem::DirectoryEntry> children_value,
        std::size_t depth_value
    )
        : path(std::move(path_value)), rel(std::move(rel_value)),
          children(std::move(children_value)), index(0U), depth(depth_value) {}

    std::string path;
    std::string rel;
    std::vector<transfer_filesystem::DirectoryEntry> children;
    std::size_t index;
    std::size_t depth;
};

ExportStream::ExportStream(
    const PreparedExport& export_request,
    const std::vector<std::string>& root_plan,
    std::vector<TransferWarning> warnings
)
    : error_(), export_request_(export_request), root_plan_(root_plan),
      warnings_(std::move(warnings)), matcher_(new transfer_glob::Matcher(export_request.exclude)),
      dir_stack_(), followed_inodes_(), root_index_(0U), root_started_(false),
      root_entry_emitted_(false), pending_directory_entry_end_(false), entry_open_(false),
      entry_is_file_(false), entry_path_(), file_(nullptr), entry_remaining_(0U), bytes_(0U),
      entries_(0U), max_bytes_(export_request.limits.max_archive_bytes),
      max_entry_bytes_(export_request.limits.max_entry_bytes), complete_(false) {
    if (root_plan_.size() != export_request_.prepared.size()) {
        throw TransferFailure(
            TransferRpcCode::Internal,
            "destination root plan does not match source roots"
        );
    }
    check_stop(export_request_.stop);
}

ExportStream::~ExportStream() {
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
}

bool ExportStream::begin_next_root(ExportStep* step) {
    check_stop(export_request_.stop);
    if (root_index_ >= root_plan_.size()) {
        step->kind = ExportStep::Complete;
        step->complete.entries = entries_;
        step->complete.files = 0U;
        step->complete.directories = 0U;
        step->complete.bytes = bytes_;
        step->complete.destination_state = remote_exec::wire::DestinationState::Merged;
        step->complete.warnings = to_wire_warnings(warnings_);
        complete_ = true;
        return true;
    }
    if (root_index_ >= export_request_.prepared.size()) {
        error_ = "destination root plan does not match source roots";
        return false;
    }
    step->kind = ExportStep::RootStart;
    step->root_start.root_index = static_cast<std::uint32_t>(root_index_);
    step->root_start.name = root_plan_[root_index_];
    root_started_ = true;
    root_entry_emitted_ = false;
    followed_inodes_.clear();
    return true;
}

bool ExportStream::next_entry(ExportStep* step, std::string* error) {
    check_stop(export_request_.stop);
    if (!root_entry_emitted_) {
        const ExportRoot& root = export_request_.prepared[root_index_];
        if (export_request_.authorizer) {
            export_request_.authorizer(root.path);
        }
        path_utils::PathMetadata metadata;
        (void)path_utils::path_metadata_no_follow(root.path, &metadata);
        if (root.kind == remote_exec::wire::RootKind::File) {
            if (metadata.size > max_entry_bytes_) {
                throw TransferFailure(
                    TransferRpcCode::LimitExceeded,
                    "transfer entry exceeds transfer_limits.max_entry_bytes"
                );
            }
            step->kind = ExportStep::EntryStart;
            step->entry_start = remote_exec::wire::EntryStart();
            step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
            fill_file_entry(&step->entry_start, std::string(), metadata);
            ++entries_;
            entry_open_ = true;
            entry_is_file_ = true;
            entry_path_ = root.path;
            entry_remaining_ = metadata.size;
            file_ = path_utils::open_file(root.path, "rb");
            if (file_ == nullptr) {
                *error = "unable to open transfer source file `" + root.path + "`";
                return false;
            }
            root_entry_emitted_ = true;
            return true;
        }
        if (root.kind == remote_exec::wire::RootKind::Symlink) {
            std::string target;
            if (!path_utils::read_symlink_target(root.path, &target)) {
                *error = "unable to read symlink " + root.path;
                return false;
            }
            step->kind = ExportStep::EntryStart;
            step->entry_start = remote_exec::wire::EntryStart();
            step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
            fill_symlink_entry(&step->entry_start, std::string(), target);
            ++entries_;
            entry_open_ = true;
            entry_is_file_ = false;
            entry_path_ = root.path;
            root_entry_emitted_ = true;
            return true;
        }
        step->kind = ExportStep::EntryStart;
        step->entry_start = remote_exec::wire::EntryStart();
        step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
        fill_directory_entry(&step->entry_start, std::string());
        ++entries_;
        std::shared_ptr<ExportDirectoryFrame> frame(new ExportDirectoryFrame(
            root.path,
            std::string(),
            transfer_filesystem::list_directory_entries(root.path),
            0U
        ));
        dir_stack_.push_back(frame);
        pending_directory_entry_end_ = true;
        root_entry_emitted_ = true;
        return true;
    }

    while (!dir_stack_.empty()) {
        check_stop(export_request_.stop);
        std::shared_ptr<ExportDirectoryFrame> frame = dir_stack_.back();
        if (frame->index >= frame->children.size()) {
            dir_stack_.pop_back();
            continue;
        }
        const transfer_filesystem::DirectoryEntry child = frame->children[frame->index++];
        const std::string child_path = transfer_filesystem::join_path(frame->path, child.name);
        const std::string child_rel = normalize_relative(frame->rel, child.name);
        if (child.is_directory) {
            if (matcher_->is_excluded_directory(child_rel)) {
                continue;
            }
        } else if (matcher_->is_excluded_path(child_rel)) {
            continue;
        }
        if (export_request_.authorizer) {
            export_request_.authorizer(child_path);
        }
        if (child.is_directory) {
            step->kind = ExportStep::EntryStart;
            step->entry_start = remote_exec::wire::EntryStart();
            step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
            fill_directory_entry(&step->entry_start, child_rel);
            ++entries_;
            dir_stack_.push_back(
                std::shared_ptr<ExportDirectoryFrame>(new ExportDirectoryFrame(
                    child_path,
                    child_rel,
                    transfer_filesystem::list_directory_entries(child_path),
                    frame->depth + 1U
                ))
            );
            pending_directory_entry_end_ = true;
            return true;
        }
        if (child.is_symlink) {
            if (export_request_.symlink_mode == TransferSymlinkMode::Skip) {
                add_skipped_symlink(&warnings_, child_rel);
                continue;
            }
            if (export_request_.symlink_mode == TransferSymlinkMode::Preserve) {
                std::string target;
                if (!path_utils::read_symlink_target(child_path, &target)) {
                    *error = "unable to read symlink " + child_path;
                    return false;
                }
                step->kind = ExportStep::EntryStart;
                step->entry_start = remote_exec::wire::EntryStart();
                step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
                fill_symlink_entry(&step->entry_start, child_rel, target);
                ++entries_;
                entry_open_ = true;
                entry_is_file_ = false;
                entry_path_ = child_path;
                return true;
            }
            if (transfer_filesystem::is_directory_follow(child_path)) {
                if (frame->depth >= 256U) {
                    add_skipped_symlink(&warnings_, child_rel);
                    continue;
                }
                path_utils::FileIdentity identity;
                if (path_utils::file_identity(child_path, &identity) && identity.valid) {
                    const std::pair<unsigned long long, unsigned long long> key(
                        identity.device,
                        identity.file
                    );
                    if (followed_inodes_.count(key) != 0U) {
                        add_skipped_symlink(&warnings_, child_rel);
                        continue;
                    }
                    followed_inodes_.insert(key);
                }
                step->kind = ExportStep::EntryStart;
                step->entry_start = remote_exec::wire::EntryStart();
                step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
                fill_directory_entry(&step->entry_start, child_rel);
                ++entries_;
                dir_stack_.push_back(
                    std::shared_ptr<ExportDirectoryFrame>(new ExportDirectoryFrame(
                        child_path,
                        child_rel,
                        transfer_filesystem::list_directory_entries(child_path),
                        frame->depth + 1U
                    ))
                );
                pending_directory_entry_end_ = true;
                return true;
            }
            if (transfer_filesystem::is_regular_file_follow(child_path)) {
                path_utils::PathMetadata followed;
                (void)path_utils::path_metadata(child_path, &followed);
                if (followed.size > max_entry_bytes_) {
                    throw TransferFailure(
                        TransferRpcCode::LimitExceeded,
                        "transfer entry exceeds transfer_limits.max_entry_bytes"
                    );
                }
                step->kind = ExportStep::EntryStart;
                step->entry_start = remote_exec::wire::EntryStart();
                step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
                fill_file_entry(&step->entry_start, child_rel, followed);
                ++entries_;
                entry_open_ = true;
                entry_is_file_ = true;
                entry_path_ = child_path;
                entry_remaining_ = followed.size;
                file_ = path_utils::open_file(child_path, "rb");
                if (file_ == nullptr) {
                    *error = "unable to open transfer source file `" + child_path + "`";
                    return false;
                }
                return true;
            }
            add_skipped_unsupported(&warnings_, child_rel);
            continue;
        }
        if (child.is_regular_file) {
            path_utils::PathMetadata metadata;
            (void)path_utils::path_metadata_no_follow(child_path, &metadata);
            if (metadata.size > max_entry_bytes_) {
                throw TransferFailure(
                    TransferRpcCode::LimitExceeded,
                    "transfer entry exceeds transfer_limits.max_entry_bytes"
                );
            }
            step->kind = ExportStep::EntryStart;
            step->entry_start = remote_exec::wire::EntryStart();
            step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
            fill_file_entry(&step->entry_start, child_rel, metadata);
            ++entries_;
            entry_open_ = true;
            entry_is_file_ = true;
            entry_path_ = child_path;
            entry_remaining_ = metadata.size;
            file_ = path_utils::open_file(child_path, "rb");
            if (file_ == nullptr) {
                *error = "unable to open transfer source file `" + child_path + "`";
                return false;
            }
            return true;
        }
        add_skipped_unsupported(&warnings_, child_rel);
    }
    return false;
}

bool ExportStream::next(ExportStep* step, std::string* error) {
    check_stop(export_request_.stop);
    if (complete_) {
        return false;
    }
    for (;;) {
        check_stop(export_request_.stop);
        if (!root_started_) {
            return begin_next_root(step);
        }
        if (pending_directory_entry_end_) {
            pending_directory_entry_end_ = false;
            step->kind = ExportStep::EntryEnd;
            return true;
        }
        if (entry_open_) {
            if (entry_is_file_ && entry_remaining_ > 0U) {
                const std::size_t wanted = static_cast<std::size_t>(
                    std::min<std::uint64_t>(entry_remaining_, EXPORT_CHUNK_BYTES)
                );
                std::vector<char> buffer(wanted);
                const std::size_t received = stdio_retry::fread_some(file_, &buffer[0], wanted);
                if (received == 0U) {
                    *error = "unable to read transfer source file `" + entry_path_ + "`";
                    return false;
                }
                bytes_ += static_cast<std::uint64_t>(received);
                if (bytes_ > max_bytes_) {
                    throw TransferFailure(
                        TransferRpcCode::LimitExceeded,
                        "transfer exceeds transfer_limits.max_archive_bytes"
                    );
                }
                entry_remaining_ -= static_cast<std::uint64_t>(received);
                step->kind = ExportStep::Data;
                step->data.assign(
                    reinterpret_cast<const std::uint8_t*>(&buffer[0]),
                    reinterpret_cast<const std::uint8_t*>(&buffer[0]) + received
                );
                return true;
            }
            if (file_ != nullptr) {
                std::fclose(file_);
                file_ = nullptr;
            }
            entry_open_ = false;
            entry_is_file_ = false;
            entry_path_.clear();
            step->kind = ExportStep::EntryEnd;
            return true;
        }
        if (!root_entry_emitted_) {
            if (next_entry(step, error)) {
                return true;
            }
            if (!error->empty()) {
                return false;
            }
        }
        if (!dir_stack_.empty()) {
            if (next_entry(step, error)) {
                return true;
            }
            if (!error->empty()) {
                return false;
            }
        }
        ++root_index_;
        root_started_ = false;
        root_entry_emitted_ = false;
        followed_inodes_.clear();
    }
}

PreparedImport prepare_import(
    const DaemonConfig& config,
    const PathResolutionContext& paths,
    const remote_exec::wire::ImportOpen& open,
    const std::shared_ptr<StopSignal>& stop,
    const std::string& endpoint_id
) {
    check_stop(stop);
    if (open.roots.empty()) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer has no source roots");
    }
    if (open.compression != remote_exec::wire::TransferCompression::None) {
        throw TransferFailure(
            TransferRpcCode::CompressionUnsupported,
            "this daemon does not support transfer compression"
        );
    }
    PreparedImport plan;
    plan.roots = open.roots;
    plan.overwrite = static_cast<TransferOverwrite>(open.overwrite);
    plan.create_parent = open.create_parent;
    plan.limits = config.transfer_limits;
    plan.stop = stop;
    const std::shared_ptr<std::map<std::string, std::string>> auth_cache =
        std::make_shared<std::map<std::string, std::string>>();
    if (!sandbox_is_unrestricted(paths.active_sandbox, SANDBOX_WRITE)) {
        plan.authorizer = [paths, auth_cache, stop](const std::string& path) {
            check_stop(stop);
            authorize_destination(paths, path, auth_cache.get());
        };
    }

    const std::string destination =
        resolve_absolute_transfer_path(open.destination, paths.windows_posix_root);
    if (plan.authorizer)
        plan.authorizer(destination);
    path_utils::PathMetadata destination_metadata;
    const bool destination_existed =
        path_utils::path_metadata_no_follow(destination, &destination_metadata);
    const bool destination_is_dir = destination_existed && destination_metadata.is_directory;
    plan.destination_existed = destination_existed;

    const remote_exec::wire::TransferMode requested_mode = open.mode;
    remote_exec::wire::TransferMode resolved_mode = requested_mode;
    if (requested_mode == remote_exec::wire::TransferMode::Exact) {
        if (open.roots.size() != 1U) {
            throw TransferFailure(
                TransferRpcCode::BadRequest,
                "exact transfer destination accepts one source root"
            );
        }
        plan.root_paths.push_back(destination);
    } else if (requested_mode == remote_exec::wire::TransferMode::IntoDirectory) {
        if (destination_existed && !destination_is_dir) {
            throw TransferFailure(
                TransferRpcCode::DestinationUnsupported,
                "into_directory destination must be a directory"
            );
        }
        resolved_mode = remote_exec::wire::TransferMode::IntoDirectory;
    } else {
        if (destination_is_dir || open.roots.size() > 1U) {
            resolved_mode = remote_exec::wire::TransferMode::IntoDirectory;
        } else {
            if (open.roots.size() != 1U) {
                throw TransferFailure(
                    TransferRpcCode::BadRequest,
                    "auto transfer destination accepts one source root unless the destination is a "
                    "directory"
                );
            }
            resolved_mode = remote_exec::wire::TransferMode::Exact;
            plan.root_paths.push_back(destination);
        }
    }
    if (resolved_mode == remote_exec::wire::TransferMode::IntoDirectory) {
        for (std::size_t i = 0U; i < open.roots.size(); ++i) {
            std::string name = open.roots[i].name;
            while (!name.empty()
                   && (name[name.size() - 1] == '/' || name[name.size() - 1] == '\\')) {
                name.erase(name.size() - 1);
            }
            if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos
                || name.find('\\') != std::string::npos) {
                throw TransferFailure(
                    TransferRpcCode::BadRequest,
                    "source root name is not a valid destination name"
                );
            }
            plan.root_paths.push_back(transfer_filesystem::join_path(destination, name));
        }
    }

    DestinationNames names;
    std::vector<std::string> positions;
    for (std::size_t i = 0U; i < plan.root_paths.size(); ++i) {
        check_stop(stop);
        const std::string position = entry_location(plan.root_paths[i], names);
        for (const auto& previous : positions) {
            if (paths_overlap(position, previous)) {
                throw TransferFailure(
                    TransferRpcCode::DestinationExists,
                    "transfer destination roots overlap"
                );
            }
        }
        positions.push_back(position);
    }
    if (!endpoint_id.empty() && open.source_endpoint_id == endpoint_id) {
        for (const auto& root : open.roots) {
            check_stop(stop);
            if (!root.source_path.has
                || !transfer_filesystem::is_absolute_path(root.source_path.value)) {
                throw TransferFailure(
                    TransferRpcCode::BadRequest,
                    "same-endpoint transfer requires an absolute source root path"
                );
            }
            // Both source and target positions use no-follow leaves. A target
            // symlink will be replaced, so its referent is not a destination.
            const std::string source = entry_location(root.source_path.value, names);
            for (std::size_t i = 0U; i < positions.size(); ++i) {
                if (paths_overlap(source, positions[i])) {
                    throw TransferFailure(
                        TransferRpcCode::DestinationExists,
                        "transfer source and destination roots overlap on the same endpoint"
                    );
                }
                path_utils::FileIdentity source_id, destination_id;
                if (root.kind == remote_exec::wire::RootKind::File
                    && path_utils::file_identity_no_follow(source, &source_id)
                    && path_utils::file_identity_no_follow(positions[i], &destination_id)
                    && source_id.device == destination_id.device
                    && source_id.file == destination_id.file) {
                    throw TransferFailure(
                        TransferRpcCode::DestinationExists,
                        "transfer source and destination identify the same file"
                    );
                }
            }
        }
    }

    // All later writes and reports use these native no-follow locations. This
    // also keeps sandbox checks on the same directory entries as the writer.
    plan.root_paths = positions;
    if (plan.authorizer) {
        for (const auto& position : positions)
            plan.authorizer(position);
    }
    const std::string parent = parent_of(destination);
    if (!parent.empty() && !path_exists_no_follow(parent)) {
        if (!plan.create_parent) {
            throw TransferFailure(
                TransferRpcCode::ParentMissing,
                "destination parent `" + parent + "` does not exist"
            );
        }
        // Preparation is read-only; the first accepted entry creates parents.
    }

    plan.accept.destination_mode = resolved_mode;
    plan.accept.resolved_destination =
        plan.root_paths.size() == 1U ? plan.root_paths[0] : destination;
    plan.accept.compression = remote_exec::wire::TransferCompression::None;
    for (std::size_t i = 0U; i < plan.root_paths.size(); ++i) {
        plan.accept.root_plan.push_back(basename_of(plan.root_paths[i]));
    }
    return plan;
}

ImportWriter::ImportWriter(const PreparedImport& plan)
    : plan_(plan), roots_started_(plan.root_paths.size(), false), written_(plan.root_paths.size()),
      current_root_(0U), has_current_root_(false), entry_open_(false), current_is_file_(false),
      current_is_directory_(false), current_file_(nullptr), current_path_(), current_rel_(),
      current_size_(0U), current_written_(0U), current_has_mode_(false), current_mode_(0U),
      entries_(0U), files_(0U), directories_(0U), bytes_(0U), committed_roots_(), modified_(false),
      finished_(false), terminal_state_(remote_exec::wire::DestinationState::Unchanged),
      names_(new DestinationNames()) {
    check_active();
}

ImportWriter::~ImportWriter() {
    close_current();
}

void ImportWriter::close_current(bool checked) {
    if (current_file_ == nullptr) {
        return;
    }
    const bool flush_failed = checked && std::fflush(current_file_) != 0;
    const bool close_failed = std::fclose(current_file_) != 0;
    current_file_ = nullptr;
    if (checked && (flush_failed || close_failed)) {
        throw TransferFailure(
            TransferRpcCode::Internal,
            "unable to close destination file `" + current_path_ + "`"
        );
    }
    if (checked && current_has_mode_) {
        check_active();
        if (!path_utils::set_path_mode(current_path_, current_mode_)) {
            throw TransferFailure(
                TransferRpcCode::Internal,
                "unable to set destination file mode `" + current_path_ + "`"
            );
        }
    }
}

void ImportWriter::check_active() const {
    if (finished_) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer writer already finished");
    }
    check_stop(plan_.stop);
}

void ImportWriter::commit_current_root() {
    if (!has_current_root_) {
        return;
    }
    has_current_root_ = false;
    committed_roots_.push_back(plan_.root_paths[current_root_]);
}

void ImportWriter::begin_root(std::uint32_t root_index, const std::string& name) {
    check_active();
    if (entry_open_ || current_file_ != nullptr) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer root changed during an entry");
    }
    if (root_index >= plan_.root_paths.size()) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer referenced an unknown root");
    }
    if (roots_started_[root_index]) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer root started twice");
    }
    if (root_index >= plan_.accept.root_plan.size() || plan_.accept.root_plan[root_index] != name) {
        throw TransferFailure(
            TransferRpcCode::BadRequest,
            "transfer root name does not match the plan"
        );
    }
    const std::string position = entry_location(plan_.root_paths[root_index], *names_);
    for (std::size_t i = 0U; i < roots_started_.size(); ++i) {
        if (roots_started_[i]
            && paths_overlap(position, entry_location(plan_.root_paths[i], *names_))) {
            throw TransferFailure(
                TransferRpcCode::DestinationExists,
                "transfer destination roots identify the same entry"
            );
        }
    }
    if (plan_.overwrite != TransferOverwrite::Replace) {
        commit_current_root();
    }
    roots_started_[root_index] = true;
    current_root_ = root_index;
    has_current_root_ = true;
}

void ImportWriter::ensure_parent(const std::string& path) {
    check_active();
    const std::string parent = parent_of(path);
    if (parent.empty() || path_exists_no_follow(parent)) {
        return;
    }
    check_active();
    modified_ = true;
    path_utils::create_parent_directories(path);
}

void ImportWriter::remove_existing(const std::string& path) {
    check_active();
    modified_ = true;
    transfer_filesystem::replace_existing_path(path, plan_.authorizer);
}

void ImportWriter::begin_entry(const remote_exec::wire::EntryStart& entry) {
    check_active();
    if (entry_open_ || current_file_ != nullptr) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer entry already open");
    }
    const std::size_t index = entry.root_index;
    if (index >= plan_.root_paths.size() || !roots_started_[index] || !has_current_root_
        || index != current_root_) {
        throw TransferFailure(
            TransferRpcCode::BadRequest,
            "transfer entry referenced an inactive root"
        );
    }
    if (entry.size > plan_.limits.max_entry_bytes) {
        throw TransferFailure(
            TransferRpcCode::LimitExceeded,
            "transfer entry exceeds transfer_limits.max_entry_bytes"
        );
    }
    if (transfer_filesystem::is_absolute_path(entry.rel_path)) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer entry path must be relative");
    }
    const std::string rel = entry_key(index, path_key(entry.rel_path));
    std::set<std::string>& written = written_[index];
    if (written.find(rel) != written.end()) {
        throw TransferFailure(
            TransferRpcCode::DestinationExists,
            "duplicate transfer entry `" + entry.rel_path + "`"
        );
    }
    const std::string path = rel.empty()
                                 ? plan_.root_paths[index]
                                 : transfer_filesystem::join_path(plan_.root_paths[index], rel);
    if (plan_.authorizer) {
        plan_.authorizer(path);
    }
    ensure_parent(path);
    current_path_ = path;
    current_rel_ = rel;
    current_size_ = entry.size;
    current_written_ = 0U;
    current_is_file_ = false;
    current_is_directory_ = false;
    current_has_mode_ = entry.mode.has;
    current_mode_ = entry.mode.has ? entry.mode.value : 0U;

    if (entry.kind == remote_exec::wire::EntryKind::Directory) {
        if (path_exists_no_follow(path) && !is_directory_no_follow(path)) {
            path_utils::PathMetadata existing;
            (void)path_utils::path_metadata_no_follow(path, &existing);
            if (plan_.overwrite == TransferOverwrite::Fail
                || (!existing.is_symlink && plan_.overwrite != TransferOverwrite::Replace)) {
                throw TransferFailure(
                    TransferRpcCode::DestinationExists,
                    "destination entry `" + path + "` conflicts with an existing entry"
                );
            }
            remove_existing(path);
        } else if (path_exists_no_follow(path) && plan_.overwrite == TransferOverwrite::Fail) {
            throw TransferFailure(
                TransferRpcCode::DestinationExists,
                "destination entry `" + path + "` already exists"
            );
        }
        check_active();
        if (!path_exists_no_follow(path)) {
            modified_ = true;
        }
        transfer_filesystem::make_directory_if_missing(path);
        current_is_directory_ = true;
        if (current_has_mode_) {
            check_active();
            modified_ = true;
            if (!path_utils::set_path_mode(path, current_mode_)) {
                throw TransferFailure(
                    TransferRpcCode::Internal,
                    "unable to set destination directory mode `" + path + "`"
                );
            }
        }
    } else if (entry.kind == remote_exec::wire::EntryKind::File) {
        path_utils::PathMetadata existing;
        if (path_utils::path_metadata_no_follow(path, &existing)) {
            if (plan_.overwrite == TransferOverwrite::Fail) {
                throw TransferFailure(
                    TransferRpcCode::DestinationExists,
                    "destination entry `" + path + "` already exists"
                );
            }
            if (existing.is_symlink) {
                remove_existing(path);
            } else if (existing.is_directory) {
                if (plan_.overwrite != TransferOverwrite::Replace) {
                    throw TransferFailure(
                        TransferRpcCode::DestinationExists,
                        "destination entry `" + path + "` conflicts with an existing entry"
                    );
                }
                remove_existing(path);
            }
        }
        check_active();
        modified_ = true;
        current_file_ = path_utils::open_file(path, "wb");
        if (current_file_ == nullptr) {
            throw TransferFailure(
                TransferRpcCode::Internal,
                "unable to create destination file `" + path + "`"
            );
        }
        current_is_file_ = true;
    } else {
        if (!entry.symlink_target.has) {
            throw TransferFailure(TransferRpcCode::BadRequest, "symlink entry is missing a target");
        }
        if (path_exists_no_follow(path)) {
            if (plan_.overwrite == TransferOverwrite::Fail
                || (is_directory_no_follow(path)
                    && plan_.overwrite != TransferOverwrite::Replace)) {
                throw TransferFailure(
                    TransferRpcCode::DestinationExists,
                    "destination entry `" + path + "` already exists"
                );
            }
            remove_existing(path);
        }
        check_active();
        modified_ = true;
        if (!path_utils::create_symlink(entry.symlink_target.value, path)) {
            throw TransferFailure(
                TransferRpcCode::DestinationUnsupported,
                "destination symlink `" + path + "` is not supported on this host"
            );
        }
    }
    names_->remember(path);
    written.insert(entry_key(index, rel));
    entry_open_ = true;
}

std::string ImportWriter::entry_key(std::size_t index, const std::string& relative) {
    std::string key;
    std::string directory = plan_.root_paths[index];
    std::size_t begin = 0U;
    for (std::size_t i = 0U; i <= relative.size(); ++i) {
        if (i != relative.size() && relative[i] != '/')
            continue;
        const std::string component = relative.substr(begin, i - begin);
        begin = i + 1U;
        if (component.empty())
            continue;
        path_utils::PathMetadata parent;
        if (path_utils::path_metadata_no_follow(directory, &parent) && parent.is_symlink) {
            throw TransferFailure(
                TransferRpcCode::BadRequest,
                "transfer entry traverses an existing destination symlink `" + directory + "`"
            );
        }
        const std::string actual = names_->actual(path_utils::join_path(directory, component));
        key = key.empty() ? actual : key + "/" + actual;
        directory = path_utils::join_path(directory, actual);
    }
    return key;
}

void ImportWriter::data(const std::vector<std::uint8_t>& bytes) {
    check_active();
    if (!entry_open_ || !current_is_file_ || current_file_ == nullptr) {
        throw TransferFailure(
            TransferRpcCode::BadRequest,
            "transfer data arrived without a file entry"
        );
    }
    if (bytes.size() > current_size_ - current_written_) {
        throw TransferFailure(
            TransferRpcCode::BadRequest,
            "transfer entry received more bytes than declared"
        );
    }
    if (bytes_ > plan_.limits.max_archive_bytes
        || bytes.size() > plan_.limits.max_archive_bytes - bytes_) {
        throw TransferFailure(
            TransferRpcCode::LimitExceeded,
            "transfer exceeds transfer_limits.max_archive_bytes"
        );
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        check_active();
        errno = 0;
        const std::size_t accepted =
            std::fwrite(&bytes[offset], 1U, bytes.size() - offset, current_file_);
        current_written_ += static_cast<std::uint64_t>(accepted);
        bytes_ += static_cast<std::uint64_t>(accepted);
        offset += accepted;
        if (std::ferror(current_file_)) {
#ifndef _WIN32
            if (errno == EINTR) {
                std::clearerr(current_file_);
                continue;
            }
#endif
        }
        if (accepted == 0U || std::ferror(current_file_)) {
            throw TransferFailure(
                TransferRpcCode::Internal,
                "unable to write destination file `" + current_path_ + "`"
            );
        }
    }
}

void ImportWriter::end_entry() {
    check_active();
    if (!entry_open_) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer entry ended without starting");
    }
    if (current_is_file_) {
        if (current_written_ != current_size_) {
            throw TransferFailure(
                TransferRpcCode::BadRequest,
                "transfer entry ended before all declared bytes arrived"
            );
        }
        close_current(true);
    }
    ++entries_;
    if (current_is_directory_) {
        ++directories_;
    } else {
        ++files_;
    }
    entry_open_ = false;
    current_is_file_ = false;
    current_is_directory_ = false;
}

void ImportWriter::remove_unwritten(const std::string& root, const std::set<std::string>& written) {
    check_active();
    if (!is_directory_no_follow(root)) {
        return;
    }
    std::vector<std::string> stack(1U, root);
    while (!stack.empty()) {
        check_active();
        const std::string directory = stack.back();
        stack.pop_back();
        const std::vector<transfer_filesystem::DirectoryEntry> children =
            transfer_filesystem::list_directory_entries(directory);
        for (std::size_t i = 0U; i < children.size(); ++i) {
            check_active();
            const std::string child = transfer_filesystem::join_path(directory, children[i].name);
            std::string rel = child.substr(root.size());
            while (!rel.empty() && (rel[0] == '/' || rel[0] == '\\')) {
                rel.erase(0U, 1U);
            }
            for (std::size_t c = 0U; c < rel.size(); ++c) {
                if (rel[c] == '\\')
                    rel[c] = '/';
            }
            if (written.find(rel) == written.end()) {
                remove_existing(child);
            } else if (is_directory_no_follow(child)) {
                stack.push_back(child);
            }
        }
    }
}

remote_exec::wire::TransferComplete ImportWriter::summary(
    remote_exec::wire::DestinationState state
) const {
    remote_exec::wire::TransferComplete complete;
    complete.entries = entries_;
    complete.files = files_;
    complete.directories = directories_;
    complete.bytes = bytes_;
    complete.destination_state = state;
    complete.committed_roots = committed_roots_;
    return complete;
}

remote_exec::wire::TransferComplete ImportWriter::finish() {
    check_active();
    if (entry_open_ || current_file_ != nullptr) {
        throw TransferFailure(TransferRpcCode::BadRequest, "transfer ended during an open entry");
    }
    if (std::find(roots_started_.begin(), roots_started_.end(), false) != roots_started_.end()) {
        throw TransferFailure(
            TransferRpcCode::BadRequest,
            "transfer ended before every source root arrived"
        );
    }
    if (plan_.overwrite == TransferOverwrite::Replace) {
        for (std::size_t i = 0U; i < plan_.root_paths.size(); ++i) {
            check_active();
            remove_unwritten(plan_.root_paths[i], written_[i]);
            committed_roots_.push_back(plan_.root_paths[i]);
        }
        has_current_root_ = false;
    } else {
        commit_current_root();
    }
    check_active();
    terminal_state_ = !plan_.destination_existed ? remote_exec::wire::DestinationState::Created
                      : plan_.overwrite == TransferOverwrite::Replace
                          ? remote_exec::wire::DestinationState::Replaced
                          : remote_exec::wire::DestinationState::Merged;
    finished_ = true;
    return summary(terminal_state_);
}

remote_exec::wire::TransferComplete ImportWriter::abort() {
    if (!finished_) {
        close_current();
        entry_open_ = false;
        current_is_file_ = false;
        current_is_directory_ = false;
        terminal_state_ = modified_ ? remote_exec::wire::DestinationState::Partial
                                    : remote_exec::wire::DestinationState::Unchanged;
        finished_ = true;
    }
    return summary(terminal_state_);
}

} // namespace transfer_stream
