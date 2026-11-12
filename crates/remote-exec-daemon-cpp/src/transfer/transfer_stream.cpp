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

namespace {

const std::size_t EXPORT_CHUNK_BYTES = 64U * 1024U;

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
    return path_utils::parent_directory(path);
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

bool same_name(const std::string& left, const std::string& right) {
#ifdef _WIN32
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0U; i < left.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(left[i]))
            != std::tolower(static_cast<unsigned char>(right[i]))) {
            return false;
        }
    }
    return true;
#else
    return left == right;
#endif
}

} // namespace

PreparedExport prepare_export(
    const DaemonConfig& config,
    const PathResolutionContext& paths,
    const std::string& source_endpoint_id,
    const remote_exec::wire::ExportOpen& open
) {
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
    result.source_endpoint_id = source_endpoint_id;
    result.symlink_mode = static_cast<TransferSymlinkMode>(open.symlink_mode);
    result.exclude = open.exclude;
    if (paths.active_sandbox != nullptr) {
        const PathAuthority authority(paths);
        const std::shared_ptr<std::map<std::string, std::string>> auth_cache =
            std::make_shared<std::map<std::string, std::string>>();
        result.authorizer = [authority, auth_cache](const std::string& path) {
            (void)authority.resolve_cached_from("", path, SANDBOX_READ, auth_cache.get());
        };
    }
    for (std::size_t i = 0U; i < open.sources.size(); ++i) {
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
}

ExportStream::~ExportStream() {
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
}

bool ExportStream::begin_next_root(ExportStep* step) {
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
    if (!root_entry_emitted_) {
        const ExportRoot& root = export_request_.prepared[root_index_];
        if (export_request_.authorizer) {
            export_request_.authorizer(root.path);
        }
        path_utils::PathMetadata metadata;
        (void)path_utils::path_metadata_no_follow(root.path, &metadata);
        if (root.kind == remote_exec::wire::RootKind::File) {
            if (metadata.size > max_entry_bytes_) {
                *error = "transfer entry exceeds transfer_limits.max_entry_bytes";
                return false;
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
                    *error = "transfer entry exceeds transfer_limits.max_entry_bytes";
                    return false;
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
                *error = "transfer entry exceeds transfer_limits.max_entry_bytes";
                return false;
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
    if (complete_) {
        return false;
    }
    for (;;) {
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
                    *error = "transfer exceeds transfer_limits.max_archive_bytes";
                    return false;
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
    const remote_exec::wire::ImportOpen& open
) {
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
    if (paths.active_sandbox != nullptr) {
        const PathAuthority authority(paths);
        const std::shared_ptr<std::map<std::string, std::string>> auth_cache =
            std::make_shared<std::map<std::string, std::string>>();
        plan.authorizer = [authority, auth_cache](const std::string& path) {
            (void)authority.resolve_cached_from("", path, SANDBOX_WRITE, auth_cache.get());
        };
    }

    const std::string destination =
        resolve_authorized_transfer_path(paths, open.destination, SANDBOX_WRITE);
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
        std::vector<std::string> seen;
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
            for (std::size_t s = 0U; s < seen.size(); ++s) {
                if (same_name(seen[s], name)) {
                    throw TransferFailure(
                        TransferRpcCode::DestinationExists,
                        "duplicate transfer source root `" + name + "`"
                    );
                }
            }
            seen.push_back(name);
            plan.root_paths.push_back(transfer_filesystem::join_path(destination, name));
        }
    }

    const std::string parent = parent_of(destination);
    if (!parent.empty() && !path_exists_no_follow(parent)) {
        if (!plan.create_parent) {
            throw TransferFailure(
                TransferRpcCode::ParentMissing,
                "destination parent `" + parent + "` does not exist"
            );
        }
        path_utils::create_parent_directories(destination);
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
      current_file_(nullptr), current_path_(), current_rel_(), current_size_(0U),
      current_written_(0U), current_has_mode_(false), current_mode_(0U), entries_(0U), files_(0U),
      directories_(0U), bytes_(0U), committed_roots_() {
}

ImportWriter::~ImportWriter() {
    close_current();
}

void ImportWriter::close_current() {
    if (current_file_ != nullptr) {
        std::fclose(current_file_);
        current_file_ = nullptr;
        if (current_has_mode_) {
            path_utils::set_path_mode(current_path_, current_mode_);
        }
    }
}

void ImportWriter::commit_current_root() {
    if (!has_current_root_) {
        return;
    }
    has_current_root_ = false;
    committed_roots_.push_back(plan_.roots[current_root_].name);
}

void ImportWriter::begin_root(std::uint32_t root_index, const std::string& name) {
    if (root_index >= plan_.root_paths.size()) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer referenced an unknown root"
        );
    }
    if (roots_started_[root_index]) {
        throw TransferFailure(TransferRpcCode::TransferFailed, "transfer root started twice");
    }
    if (root_index >= plan_.accept.root_plan.size() || plan_.accept.root_plan[root_index] != name) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer root name does not match the plan"
        );
    }
    commit_current_root();
    roots_started_[root_index] = true;
    current_root_ = root_index;
    has_current_root_ = true;
}

void ImportWriter::ensure_parent(const std::string& path) {
    const std::string parent = parent_of(path);
    if (parent.empty() || path_exists_no_follow(parent)) {
        return;
    }
    path_utils::create_parent_directories(path);
}

void ImportWriter::remove_existing(const std::string& path) {
    transfer_filesystem::replace_existing_path(path, plan_.authorizer);
}

void ImportWriter::begin_entry(const remote_exec::wire::EntryStart& entry) {
    if (entry_open_ || current_file_ != nullptr) {
        throw TransferFailure(TransferRpcCode::TransferFailed, "transfer entry already open");
    }
    const std::size_t index = entry.root_index;
    if (index >= plan_.root_paths.size() || !roots_started_[index]) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer entry referenced an unknown root"
        );
    }
    if (entry.size > plan_.limits.max_entry_bytes) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer entry exceeds transfer_limits.max_entry_bytes"
        );
    }
    if (transfer_filesystem::is_absolute_path(entry.rel_path)) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer entry path must be relative"
        );
    }
    const std::string rel = path_key(entry.rel_path);
    std::set<std::string>& written = written_[index];
    if (written.find(rel) != written.end()) {
        throw TransferFailure(
            TransferRpcCode::DestinationExists,
            "duplicate transfer entry `" + entry.rel_path + "`"
        );
    }
    written.insert(rel);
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
    current_has_mode_ = entry.mode.has;
    current_mode_ = entry.mode.has ? entry.mode.value : 0U;

    if (entry.kind == remote_exec::wire::EntryKind::Directory) {
        ++directories_;
        if (path_exists_no_follow(path) && !is_directory_no_follow(path)) {
            if (plan_.overwrite != TransferOverwrite::Replace) {
                throw TransferFailure(
                    TransferRpcCode::DestinationExists,
                    "destination entry `" + path + "` conflicts with an existing entry"
                );
            }
            remove_existing(path);
        }
        transfer_filesystem::make_directory_if_missing(path);
        if (current_has_mode_) {
            path_utils::set_path_mode(path, current_mode_);
        }
    } else if (entry.kind == remote_exec::wire::EntryKind::File) {
        ++files_;
        if (path_exists_no_follow(path)) {
            if (is_directory_no_follow(path)) {
                if (plan_.overwrite != TransferOverwrite::Replace) {
                    throw TransferFailure(
                        TransferRpcCode::DestinationExists,
                        "destination entry `" + path + "` conflicts with an existing entry"
                    );
                }
                remove_existing(path);
            } else if (plan_.overwrite == TransferOverwrite::Fail) {
                throw TransferFailure(
                    TransferRpcCode::DestinationExists,
                    "destination entry `" + path + "` already exists"
                );
            }
        }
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
            throw TransferFailure(
                TransferRpcCode::TransferFailed,
                "symlink entry is missing a target"
            );
        }
        if (path_exists_no_follow(path)) {
            if (plan_.overwrite == TransferOverwrite::Fail) {
                throw TransferFailure(
                    TransferRpcCode::DestinationExists,
                    "destination entry `" + path + "` already exists"
                );
            }
            remove_existing(path);
        }
        if (!path_utils::create_symlink(entry.symlink_target.value, path)) {
            throw TransferFailure(
                TransferRpcCode::DestinationUnsupported,
                "destination symlink `" + path + "` is not supported on this host"
            );
        }
        ++files_;
    }
    ++entries_;
    entry_open_ = true;
}

void ImportWriter::data(const std::vector<std::uint8_t>& bytes) {
    if (!entry_open_ || !current_is_file_ || current_file_ == nullptr) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer data arrived without a file entry"
        );
    }
    if (current_written_ + static_cast<std::uint64_t>(bytes.size()) > current_size_) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer entry received more bytes than declared"
        );
    }
    if (bytes_ + static_cast<std::uint64_t>(bytes.size()) > plan_.limits.max_archive_bytes) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer exceeds transfer_limits.max_archive_bytes"
        );
    }
    if (!bytes.empty()
        && !stdio_retry::fwrite_all(
            current_file_,
            reinterpret_cast<const char*>(&bytes[0]),
            bytes.size()
        )) {
        throw TransferFailure(
            TransferRpcCode::Internal,
            "unable to write destination file `" + current_path_ + "`"
        );
    }
    current_written_ += static_cast<std::uint64_t>(bytes.size());
    bytes_ += static_cast<std::uint64_t>(bytes.size());
}

void ImportWriter::end_entry() {
    if (!entry_open_) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer entry ended without starting"
        );
    }
    if (current_is_file_) {
        if (current_written_ != current_size_) {
            throw TransferFailure(
                TransferRpcCode::TransferFailed,
                "transfer entry ended before all declared bytes arrived"
            );
        }
        close_current();
    }
    entry_open_ = false;
    current_is_file_ = false;
}

void ImportWriter::remove_unwritten(const std::string& root, const std::set<std::string>& written) {
    if (!is_directory_no_follow(root)) {
        return;
    }
    std::vector<std::string> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        const std::string directory = stack.back();
        stack.pop_back();
        const std::vector<transfer_filesystem::DirectoryEntry> children =
            transfer_filesystem::list_directory_entries(directory);
        for (std::size_t i = 0U; i < children.size(); ++i) {
            const std::string child = transfer_filesystem::join_path(directory, children[i].name);
            std::string rel = child.substr(root.size());
            while (!rel.empty() && (rel[0] == '/' || rel[0] == '\\')) {
                rel.erase(0U, 1U);
            }
            for (std::size_t c = 0U; c < rel.size(); ++c) {
                if (rel[c] == '\\') {
                    rel[c] = '/';
                }
            }
            if (written.find(rel) == written.end()) {
                remove_existing(child);
                continue;
            }
            if (is_directory_no_follow(child)) {
                stack.push_back(child);
            }
        }
    }
}

remote_exec::wire::TransferComplete ImportWriter::finish() {
    if (entry_open_ || current_file_ != nullptr) {
        throw TransferFailure(
            TransferRpcCode::TransferFailed,
            "transfer ended during an open entry"
        );
    }
    commit_current_root();
    if (plan_.overwrite == TransferOverwrite::Replace) {
        for (std::size_t i = 0U; i < plan_.root_paths.size(); ++i) {
            if (!roots_started_[i]) {
                continue;
            }
            remove_unwritten(plan_.root_paths[i], written_[i]);
        }
    }
    remote_exec::wire::TransferComplete complete;
    complete.entries = entries_;
    complete.files = files_;
    complete.directories = directories_ + (plan_.root_paths.size() > 1U ? 1U : 0U);
    complete.bytes = bytes_;
    if (!plan_.destination_existed) {
        complete.destination_state = remote_exec::wire::DestinationState::Created;
    } else if (plan_.overwrite == TransferOverwrite::Replace) {
        complete.destination_state = remote_exec::wire::DestinationState::Replaced;
    } else {
        complete.destination_state = remote_exec::wire::DestinationState::Merged;
    }
    complete.committed_roots = committed_roots_;
    return complete;
}

remote_exec::wire::TransferComplete ImportWriter::abort() {
    close_current();
    entry_open_ = false;
    current_is_file_ = false;
    remote_exec::wire::TransferComplete complete;
    complete.entries = entries_;
    complete.files = files_;
    complete.directories = directories_ + (plan_.root_paths.size() > 1U ? 1U : 0U);
    complete.bytes = bytes_;
    complete.destination_state = remote_exec::wire::DestinationState::Partial;
    complete.committed_roots = committed_roots_;
    return complete;
}

} // namespace transfer_stream
