#include "transfer/transfer_stream.h"
#include "platform/platform_macro.h"
#include <mutex>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <utility>

#include "core/stdio_retry.h"
#include "core/utf8_text.h"
#include "platform/path_encoding.h"
#include "platform/path_utils.h"
#include "policy/path_authority.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"
#include "rpc/transfer_request_utils.h"
#include "transfer/transfer_warnings.h"
#include "transfer_filesystem.h"
#include "transfer_glob.h"
#include "transfer_paths.h"

using remote_exec::contract::RpcErrorCode;

namespace transfer_stream {

#ifdef REMOTE_EXEC_CPP_TESTING
namespace {
std::mutex lifecycle_mutex;
std::function<void(bool)> lifecycle_observer;
void observed_release(bool importing) {
    std::function<void(bool)> observer;
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex);
        observer = lifecycle_observer;
    }
    if (observer)
        observer(importing);
}
} // namespace
void set_lifecycle_observer_for_testing(const std::function<void(bool)>& observer) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    lifecycle_observer = observer;
}
#endif

namespace {

const std::size_t EXPORT_CHUNK_BYTES = 256U * 1024U;

void require_wire_path(const std::string& path, RpcErrorCode code) {
    if (!utf8_text::valid(reinterpret_cast<const std::uint8_t*>(path.data()), path.size()))
        throw TransferFailure(
            code,
            "transfer path or symlink target is not valid UTF-8",
            "reason",
            "non_utf8_path"
        )
            .with_path(path);
}

std::string wire_path(
    const std::string& native,
    const std::string& codeset,
    RpcErrorCode code,
    bool component = false
) {
    if (codeset == "UTF-8") {
        require_wire_path(native, code);
        return native;
    }
    std::string text;
    try {
        text = component ? path_encoding::component_to_utf8(native, codeset)
                         : path_encoding::to_utf8_path(native, codeset);
    } catch (const path_encoding::Error&) {
        throw TransferFailure(
            code,
            "transfer path cannot be represented losslessly as UTF-8",
            "reason",
            "filename_encoding"
        )
            .with_path(native);
    }
    require_wire_path(text, code);
    return text;
}

std::string native_path(
    const std::string& text,
    const std::string& codeset,
    bool component = false
) {
    require_wire_path(text, RpcErrorCode::TransferDestinationUnsupported);
    try {
        return component ? path_encoding::component_to_native(text, codeset)
                         : path_encoding::to_native_path(text, codeset);
    } catch (const path_encoding::Error&) {
        throw TransferFailure(
            RpcErrorCode::TransferDestinationUnsupported,
            "transfer path cannot be represented in the native filename encoding",
            "reason",
            "filename_encoding"
        )
            .with_path(text);
    }
}

TransferFailure transfer_io_failure(
    RpcErrorCode code,
    const std::string& message,
    const std::string& path,
    const char* phase,
    int native_code
) {
    return TransferFailure(file_io_error_code(native_code, code), message)
        .with_path(path)
        .with_fact("phase", phase)
        .with_errno(native_code);
}

void check_stop(const std::shared_ptr<StopSignal>& stop) {
    if (stop && stop->stopped()) {
        throw TransferFailure(RpcErrorCode::TransferFailed, "transfer cancelled");
    }
}

std::string basename_of(const std::string& path) {
    return path_utils::leaf_name(path);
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

void validate_component(const std::string& part) {
    if (part.find('\0') != std::string::npos) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer path contains NUL");
    }
    validate_native_component(part);
}

std::string trim_relative(const std::string& value) {
    std::string result;
    std::size_t index = 0U;
    while (index < value.size()) {
        const std::size_t end = value.find('/', index);
        const std::size_t length = end == std::string::npos ? value.size() - index : end - index;
        const std::string part = value.substr(index, length);
        if (!part.empty() && part != ".") {
            if (part == "..")
                throw TransferFailure(
                    RpcErrorCode::BadRequest,
                    "transfer entry path escapes its root"
                );
            validate_component(part);
            if (!result.empty())
                result.push_back('/');
            result += part;
        }
        if (end == std::string::npos)
            break;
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
        warning.message = utf8_text::diagnostic(message);
        append_transfer_warning(*warnings, warning);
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

void fill_directory_entry(
    remote_exec::wire::EntryStart* entry,
    const std::string& rel,
    const path_utils::PathMetadata& metadata
) {
    entry->rel_path = rel;
    entry->kind = remote_exec::wire::EntryKind::Directory;
    entry->size = 0U;
    if (metadata.has_mode_bits) {
        entry->mode.has = true;
        entry->mode.value = metadata.mode_bits;
    }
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
                RpcErrorCode::TransferSourceUnsupported,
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
            RpcErrorCode::TransferSourceUnsupported,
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
        RpcErrorCode::TransferSourceUnsupported,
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

bool contains_path(const std::string& parent, const std::string& child) {
    if (parent == child)
        return true;
    if (child.size() <= parent.size() || child.compare(0U, parent.size(), parent) != 0)
        return false;
    return path_utils::is_separator(parent[parent.size() - 1U])
           || path_utils::is_separator(child[parent.size()]);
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
    const std::string leaf = path_utils::leaf_name(path);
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
            RpcErrorCode::TransferCompressionUnsupported,
            "this daemon does not support transfer compression"
        );
    }
    if (open.sources.empty()) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer has no source roots");
    }
    PreparedExport result;
    result.limits = config.transfer_limits;
    result.stop = stop;
    result.filename_encoding = paths.filename_encoding;
    if (open.sources.size() > result.limits.max_entries)
        throw TransferFailure(
            RpcErrorCode::TransferLimitExceeded,
            "transfer roots exceed transfer_limits.max_entries",
            "limit_resource",
            "max_entries"
        );
    result.source_endpoint_id = source_endpoint_id;
    result.symlink_mode = static_cast<TransferSymlinkMode>(open.symlink_mode);
    result.exclude = open.exclude;
    if (paths.active_sandbox != nullptr) {
        const PathAuthority authority(paths);
        const std::shared_ptr<std::map<std::string, std::string>> auth_cache =
            std::make_shared<std::map<std::string, std::string>>();
        result.authorizer = [authority, auth_cache, stop](const std::string& path) {
            check_stop(stop);
            authority.authorize_cached(path, SANDBOX_READ, auth_cache.get());
        };
    }
    for (std::size_t i = 0U; i < open.sources.size(); ++i) {
        check_stop(stop);
        const std::string source =
            resolve_authorized_transfer_path(paths, open.sources[i], SANDBOX_READ);
        path_utils::PathMetadata metadata;
        const bool inspected = path_utils::path_metadata_no_follow(source, &metadata);
        if (!inspected || !metadata.exists) {
            const int native_code = inspected ? 0 : errno;
            const bool missing = inspected || native_code == ENOENT;
            throw transfer_io_failure(
                missing ? RpcErrorCode::TransferSourceMissing : RpcErrorCode::FileReadFailed,
                "unable to inspect transfer source",
                source,
                "source_metadata",
                native_code
            );
        }
        const remote_exec::wire::RootKind kind = root_kind(source, metadata, result.symlink_mode);
        remote_exec::wire::Root root;
        root.name = wire_path(
            basename_of(source),
            paths.filename_encoding,
            RpcErrorCode::TransferSourceUnsupported,
            true
        );
        transfer_path_limit(result.limits, root.name);
        root.kind = kind;
        root.source_path.has = true;
        root.source_path.value = wire_path(
            kind == remote_exec::wire::RootKind::Symlink
                ? entry_location(source)
                : actual_components(canonicalize_for_sandbox(source)),
            paths.filename_encoding,
            RpcErrorCode::TransferSourceUnsupported
        );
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
          children(std::move(children_value)), index(0U), depth(depth_value), identity(),
          has_identity(false) {}

    std::string path;
    std::string rel;
    std::vector<transfer_filesystem::DirectoryEntry> children;
    std::size_t index;
    std::size_t depth;
    std::pair<unsigned long long, unsigned long long> identity;
    bool has_identity;
};

ExportStream::ExportStream(
    const PreparedExport& export_request,
    const std::vector<std::string>& root_plan,
    std::vector<TransferWarning> warnings
)
    : error_(), export_request_(export_request), root_plan_(root_plan),
      warnings_(std::move(warnings)), matcher_(new transfer_glob::Matcher(export_request.exclude)),
      dir_stack_(), ancestor_inodes_(), root_index_(0U), root_started_(false),
      root_entry_emitted_(false), entry_phase_(EntryPhase::None), entry_path_(), file_(nullptr),
      entry_size_hint_(0U), entry_bytes_(0U), bytes_(0U), entries_(0U),
      max_bytes_(export_request.limits.max_archive_bytes),
      max_entry_bytes_(export_request.limits.max_entry_bytes), pending_entries_(0U),
      complete_(false) {
    if (root_plan_.size() != export_request_.prepared.size()) {
        throw TransferFailure(
            RpcErrorCode::Internal,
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
#ifdef REMOTE_EXEC_CPP_TESTING
    observed_release(false);
#endif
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
    ancestor_inodes_.clear();
    return true;
}

bool ExportStream::next_entry(ExportStep* step) {
    for (;;) {
        check_stop(export_request_.stop);
        std::string path;
        std::string relative;
        std::string wire_relative;
        std::size_t depth = 0U;
        if (!root_entry_emitted_) {
            path = export_request_.prepared[root_index_].path;
            root_entry_emitted_ = true;
        } else {
            while (!dir_stack_.empty()
                   && dir_stack_.back()->index >= dir_stack_.back()->children.size()) {
                const auto completed = dir_stack_.back();
                if (completed->has_identity)
                    ancestor_inodes_.erase(completed->identity);
                pending_entries_ -= completed->children.size();
                dir_stack_.pop_back();
            }
            if (dir_stack_.empty())
                return false;
            const auto parent = dir_stack_.back();
            const auto child = parent->children[parent->index++];
            path = path_utils::join_path(parent->path, child.name);
            relative = normalize_relative(parent->rel, child.name);
            depth = parent->depth + 1U;
            wire_relative = wire_path(
                relative,
                export_request_.filename_encoding,
                RpcErrorCode::TransferSourceUnsupported
            );
            if ((child.is_directory && matcher_->is_excluded_directory(wire_relative))
                || (!child.is_directory && matcher_->is_excluded_path(wire_relative)))
                continue;
        }
        transfer_path_limit(export_request_.limits, wire_relative);
        if (export_request_.authorizer)
            export_request_.authorizer(path);
        path_utils::PathMetadata metadata;
        if (!path_utils::path_metadata_no_follow(path, &metadata)) {
            const int native_code = errno;
            throw transfer_io_failure(
                native_code == ENOENT ? RpcErrorCode::TransferSourceMissing
                                      : RpcErrorCode::FileReadFailed,
                "unable to inspect transfer source",
                path,
                "source_metadata",
                native_code
            );
        }
        if (metadata.is_symlink) {
            if (export_request_.symlink_mode == TransferSymlinkMode::Skip) {
                add_skipped_symlink(&warnings_, wire_relative);
                continue;
            }
            if (export_request_.symlink_mode == TransferSymlinkMode::Preserve) {
                std::string target;
                if (!path_utils::read_symlink_target(path, &target)) {
                    const int native_code = errno;
                    throw transfer_io_failure(
                        RpcErrorCode::FileReadFailed,
                        "unable to read transfer source symlink",
                        path,
                        "source_readlink",
                        native_code
                    );
                }
                const auto wire_target = wire_path(
                    target,
                    export_request_.filename_encoding,
                    RpcErrorCode::TransferSourceUnsupported
                );
                step->kind = ExportStep::EntryStart;
                step->entry_start = remote_exec::wire::EntryStart();
                step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
                fill_symlink_entry(&step->entry_start, wire_relative, wire_target);
                start_entry(wire_relative);
                entry_phase_ = EntryPhase::Symlink;
                entry_path_ = path;
                return true;
            }
            if (!path_utils::path_metadata(path, &metadata)) {
                const int native_code = errno;
                throw transfer_io_failure(
                    native_code == ENOENT ? RpcErrorCode::TransferSourceMissing
                                          : RpcErrorCode::FileReadFailed,
                    "unable to follow transfer source",
                    path,
                    "source_metadata",
                    native_code
                );
            }
        }
        if (metadata.is_directory) {
            if (depth > 256U) {
                throw TransferFailure(
                    RpcErrorCode::TransferSourceUnsupported,
                    "transfer source directory nesting is too deep"
                );
            }
            path_utils::FileIdentity identity;
            const bool has_identity = export_request_.symlink_mode == TransferSymlinkMode::Follow
                                      && path_utils::file_identity(path, &identity)
                                      && identity.valid;
            const std::pair<unsigned long long, unsigned long long> key(
                identity.device,
                identity.file
            );
            if (has_identity && ancestor_inodes_.count(key) != 0U) {
                throw TransferFailure(
                    RpcErrorCode::TransferSourceUnsupported,
                    "transfer source contains a symlink cycle at `" + path + "`",
                    "reason",
                    "symlink_cycle"
                );
            }
            check_stop(export_request_.stop);
            start_entry(wire_relative);
            const auto children = transfer_filesystem::list_directory_entries(
                path,
                [this, relative](const std::string& name) {
                    check_stop(export_request_.stop);
                    transfer_path_limit(
                        export_request_.limits,
                        wire_path(
                            normalize_relative(relative, name),
                            export_request_.filename_encoding,
                            RpcErrorCode::TransferSourceUnsupported
                        )
                    );
                    if (pending_entries_ >= export_request_.limits.max_entries) {
                        throw TransferFailure(
                            RpcErrorCode::TransferLimitExceeded,
                            "transfer pending directory metadata exceeds "
                            "transfer_limits.max_entries",
                            "limit_resource",
                            "max_entries"
                        );
                    }
                    ++pending_entries_;
                }
            );
            const auto frame =
                std::make_shared<ExportDirectoryFrame>(path, relative, children, depth);
            if (has_identity) {
                frame->identity = key;
                frame->has_identity = true;
                ancestor_inodes_.insert(key);
            }
            dir_stack_.push_back(frame);
            step->kind = ExportStep::EntryStart;
            step->entry_start = remote_exec::wire::EntryStart();
            step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
            fill_directory_entry(&step->entry_start, wire_relative, metadata);
            entry_phase_ = EntryPhase::DirectoryEnd;
            return true;
        }
        if (!metadata.is_regular_file) {
            add_skipped_unsupported(&warnings_, wire_relative);
            continue;
        }
        check_stop(export_request_.stop);
        file_ = path_utils::open_file(path, "rb");
        if (file_ == nullptr) {
            const int native_code = errno;
            throw transfer_io_failure(
                native_code == ENOENT ? RpcErrorCode::TransferSourceMissing
                                      : RpcErrorCode::FileReadFailed,
                "unable to open transfer source file",
                path,
                "source_open",
                native_code
            );
        }
        step->kind = ExportStep::EntryStart;
        step->entry_start = remote_exec::wire::EntryStart();
        step->entry_start.root_index = static_cast<std::uint32_t>(root_index_);
        fill_file_entry(&step->entry_start, wire_relative, metadata);
        start_entry(wire_relative);
        entry_phase_ = EntryPhase::File;
        entry_path_ = path;
        entry_size_hint_ = metadata.size;
        entry_bytes_ = 0U;
        return true;
    }
}

void ExportStream::start_entry(const std::string& relative) {
    transfer_path_limit(export_request_.limits, relative);
    if (entries_ >= export_request_.limits.max_entries) {
        throw TransferFailure(
            RpcErrorCode::TransferLimitExceeded,
            "transfer exceeds transfer_limits.max_entries",
            "limit_resource",
            "max_entries"
        );
    }
    ++entries_;
}

bool ExportStream::next(ExportStep* step, std::string* error) {
    (void)error;
    check_stop(export_request_.stop);
    if (complete_) {
        return false;
    }
    for (;;) {
        check_stop(export_request_.stop);
        if (!root_started_) {
            return begin_next_root(step);
        }
        if (entry_phase_ == EntryPhase::DirectoryEnd) {
            entry_phase_ = EntryPhase::None;
            step->kind = ExportStep::EntryEnd;
            return true;
        }
        if (entry_phase_ != EntryPhase::None) {
            if (entry_phase_ == EntryPhase::File) {
                const std::uint64_t remaining_hint =
                    entry_size_hint_ > entry_bytes_ ? entry_size_hint_ - entry_bytes_ : 0U;
                const std::size_t wanted =
                    remaining_hint > 0U
                        ? static_cast<std::size_t>(
                              std::min<std::uint64_t>(remaining_hint, EXPORT_CHUNK_BYTES)
                          )
                        : (entry_bytes_ == entry_size_hint_ ? 1U : EXPORT_CHUNK_BYTES);
                std::vector<std::uint8_t> buffer(wanted);
                const std::size_t received =
                    stdio_retry::fread_some(file_, reinterpret_cast<char*>(buffer.data()), wanted);
                if (received == 0U) {
                    if (std::ferror(file_)) {
                        const int native_code = errno;
                        throw transfer_io_failure(
                            RpcErrorCode::FileReadFailed,
                            "unable to read transfer source file",
                            entry_path_,
                            "source_read",
                            native_code
                        );
                    }
                    std::fclose(file_);
                    file_ = nullptr;
                    if (entry_bytes_ != entry_size_hint_) {
                        warn(
                            &warnings_,
                            "transfer_source_size_changed",
                            "Source entry `" + entry_path_ + "` reported "
                                + std::to_string(entry_size_hint_) + " bytes but transferred "
                                + std::to_string(entry_bytes_) + " bytes."
                        );
                    }
                    entry_phase_ = EntryPhase::None;
                    entry_path_.clear();
                    step->kind = ExportStep::EntryEnd;
                    return true;
                }
                if (entry_bytes_ > max_entry_bytes_ || received > max_entry_bytes_ - entry_bytes_) {
                    throw TransferFailure(
                        RpcErrorCode::TransferLimitExceeded,
                        "transfer entry exceeds transfer_limits.max_entry_bytes",
                        "limit_resource",
                        "max_entry_bytes"
                    );
                }
                if (bytes_ > max_bytes_ || received > max_bytes_ - bytes_) {
                    throw TransferFailure(
                        RpcErrorCode::TransferLimitExceeded,
                        "transfer exceeds transfer_limits.max_archive_bytes",
                        "limit_resource",
                        "max_archive_bytes"
                    );
                }
                bytes_ += static_cast<std::uint64_t>(received);
                entry_bytes_ += static_cast<std::uint64_t>(received);
                step->kind = ExportStep::Data;
                buffer.resize(received);
                step->data = std::move(buffer);
                return true;
            }
            if (file_ != nullptr) {
                std::fclose(file_);
                file_ = nullptr;
            }
            entry_phase_ = EntryPhase::None;
            entry_path_.clear();
            step->kind = ExportStep::EntryEnd;
            return true;
        }
        if (!root_entry_emitted_) {
            if (next_entry(step)) {
                return true;
            }
            if (!error->empty()) {
                return false;
            }
        }
        if (!dir_stack_.empty()) {
            if (next_entry(step)) {
                return true;
            }
            if (!error->empty()) {
                return false;
            }
        }
        ++root_index_;
        root_started_ = false;
        root_entry_emitted_ = false;
        ancestor_inodes_.clear();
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
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer has no source roots");
    }
    if (open.compression != remote_exec::wire::TransferCompression::None) {
        throw TransferFailure(
            RpcErrorCode::TransferCompressionUnsupported,
            "this daemon does not support transfer compression"
        );
    }
    PreparedImport plan;
    if (open.roots.size() > config.transfer_limits.max_entries)
        throw TransferFailure(
            RpcErrorCode::TransferLimitExceeded,
            "transfer roots exceed transfer_limits.max_entries",
            "limit_resource",
            "max_entries"
        );
    for (const auto& root : open.roots)
        transfer_path_limit(config.transfer_limits, root.name);
    plan.roots = open.roots;
    plan.overwrite = static_cast<TransferOverwrite>(open.overwrite);
    const remote_exec::wire::TransferDestinationSymlinkMode destination_symlink_mode =
        open.destination_symlink_mode.has
            ? open.destination_symlink_mode.value
            : remote_exec::wire::TransferDestinationSymlinkMode::Replace;
    plan.create_parent = open.create_parent;
    plan.limits = config.transfer_limits;
    plan.stop = stop;
    plan.filename_encoding = paths.filename_encoding;
    const std::shared_ptr<std::map<std::string, std::string>> auth_cache =
        std::make_shared<std::map<std::string, std::string>>();
    if (!sandbox_is_unrestricted(paths.active_sandbox, SANDBOX_WRITE)) {
        plan.authorizer = [paths, auth_cache, stop](const std::string& path) {
            check_stop(stop);
            authorize_destination(paths, path, auth_cache.get());
        };
    }

    std::string destination = resolve_absolute_transfer_path(
        open.destination,
        paths.windows_posix_root,
        paths.filename_encoding
    );
    path_utils::PathMetadata destination_metadata;
    const bool requested_destination_existed =
        path_utils::path_metadata_no_follow(destination, &destination_metadata);
    const bool destination_is_symlink =
        requested_destination_existed && destination_metadata.is_symlink;
    if (destination_is_symlink
        && destination_symlink_mode == remote_exec::wire::TransferDestinationSymlinkMode::Follow
        && plan.overwrite == TransferOverwrite::Fail) {
        throw TransferFailure(
            RpcErrorCode::TransferDestinationExists,
            "destination entry conflicts with an existing entry"
        );
    }
    if (destination_is_symlink
        && destination_symlink_mode == remote_exec::wire::TransferDestinationSymlinkMode::Follow) {
        std::string followed_path;
        if (!path_utils::resolve_followed_path(destination, &followed_path)) {
            throw TransferFailure(
                RpcErrorCode::TransferDestinationUnsupported,
                "unable to resolve destination symlink target"
            );
        }
        destination = followed_path;
        if (!path_utils::path_metadata_no_follow(destination, &destination_metadata)
            || (!destination_metadata.is_directory && !destination_metadata.is_regular_file)) {
            throw TransferFailure(
                RpcErrorCode::TransferDestinationUnsupported,
                "destination symlink does not target a regular file or directory"
            );
        }
    }
    if (plan.authorizer)
        plan.authorizer(destination);
    const bool destination_existed =
        path_utils::path_metadata_no_follow(destination, &destination_metadata);
    const bool destination_is_dir = destination_existed && destination_metadata.is_directory;
    plan.destination_existed = destination_existed;

    if (destination_is_symlink
        && destination_symlink_mode == remote_exec::wire::TransferDestinationSymlinkMode::Follow
        && open.mode == remote_exec::wire::TransferMode::Auto && open.roots.size() == 1U
        && open.roots[0].kind == remote_exec::wire::RootKind::Directory && !destination_is_dir) {
        throw TransferFailure(
            RpcErrorCode::TransferDestinationUnsupported,
            "auto transfer cannot copy a directory source to a file destination"
        );
    }

    const remote_exec::wire::TransferMode requested_mode = open.mode;
    remote_exec::wire::TransferMode resolved_mode = requested_mode;
    if (requested_mode == remote_exec::wire::TransferMode::Exact) {
        if (open.roots.size() != 1U) {
            throw TransferFailure(
                RpcErrorCode::BadRequest,
                "exact transfer destination accepts one source root"
            );
        }
        plan.root_paths.push_back(destination);
    } else if (requested_mode == remote_exec::wire::TransferMode::IntoDirectory) {
        if (destination_existed && !destination_is_dir) {
            throw TransferFailure(
                RpcErrorCode::TransferDestinationUnsupported,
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
                    RpcErrorCode::BadRequest,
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
            while (!name.empty() && name[name.size() - 1] == '/') {
                name.erase(name.size() - 1);
            }
            if (name.empty() || name == "." || name == ".."
                || name.find('/') != std::string::npos) {
                throw TransferFailure(
                    RpcErrorCode::BadRequest,
                    "source root name is not a valid destination name"
                );
            }
            validate_component(name);
            plan.root_paths.push_back(
                transfer_filesystem::join_path(
                    destination,
                    native_path(name, paths.filename_encoding, true)
                )
            );
        }
    }

    std::vector<std::string> positions;
    for (std::size_t i = 0U; i < plan.root_paths.size(); ++i) {
        check_stop(stop);
        const std::string position = entry_location(plan.root_paths[i]);
        (
            void
        )wire_path(position, paths.filename_encoding, RpcErrorCode::TransferDestinationUnsupported);
        for (const auto& previous : positions) {
            if (paths_overlap(position, previous)) {
                throw TransferFailure(
                    RpcErrorCode::TransferDestinationExists,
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
                    RpcErrorCode::BadRequest,
                    "same-endpoint transfer requires an absolute source root path"
                );
            }
            // Source roots retain their no-follow leaf semantics. Destination
            // positions already reflect the selected destination link mode.
            const std::string source =
                entry_location(native_path(root.source_path.value, paths.filename_encoding));
            for (std::size_t i = 0U; i < positions.size(); ++i) {
                if (paths_overlap(source, positions[i])) {
                    throw TransferFailure(
                        RpcErrorCode::TransferDestinationExists,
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
                        RpcErrorCode::TransferDestinationExists,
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
                RpcErrorCode::TransferParentMissing,
                "destination parent `" + parent + "` does not exist"
            );
        }
        // Preparation is read-only; the first accepted entry creates parents.
    }

    plan.accept.destination_mode = resolved_mode;
    plan.accept.resolved_destination = wire_path(
        plan.root_paths.size() == 1U ? plan.root_paths[0] : destination,
        paths.filename_encoding,
        RpcErrorCode::TransferDestinationUnsupported
    );
    plan.accept.compression = remote_exec::wire::TransferCompression::None;
    for (std::size_t i = 0U; i < plan.root_paths.size(); ++i) {
        plan.accept.root_plan.push_back(wire_path(
            basename_of(plan.root_paths[i]),
            paths.filename_encoding,
            RpcErrorCode::TransferDestinationUnsupported,
            true
        ));
    }
    return plan;
}

ImportWriter::ImportWriter(const PreparedImport& plan)
    : plan_(plan), roots_started_(plan.root_paths.size(), false), written_(plan.root_paths.size()),
      current_root_(0U), has_current_root_(false), entry_phase_(EntryPhase::None),
      current_file_(nullptr), current_path_(), current_rel_(), current_written_(0U),
      current_has_mode_(false), current_mode_(0U), entries_(0U), accepted_entries_(0U), files_(0U),
      directories_(0U), bytes_(0U), committed_roots_(), modified_(false), finished_(false),
      terminal_state_(remote_exec::wire::DestinationState::Unchanged),
      names_(new DestinationNames(plan.limits)), pending_directories_(plan.root_paths.size()),
      warnings_() {
    check_active();
}

ImportWriter::~ImportWriter() {
    // checked defaults to false; close_current only throws during checked finalization.
    // cppcheck-suppress throwInNoexceptFunction
    close_current();
#ifdef REMOTE_EXEC_CPP_TESTING
    observed_release(true);
#endif
}

void ImportWriter::close_current(bool checked) {
    if (current_file_ == nullptr) {
        return;
    }
    errno = 0;
    const bool flush_failed = checked && std::fflush(current_file_) != 0;
    const int flush_error = flush_failed ? errno : 0;
    errno = 0;
    const bool close_failed = std::fclose(current_file_) != 0;
    const int close_error = close_failed ? errno : 0;
    current_file_ = nullptr;
    if (checked && (flush_failed || close_failed)) {
        const int native_code = flush_failed ? flush_error : close_error;
        throw transfer_io_failure(
            RpcErrorCode::FileWriteFailed,
            flush_failed ? "unable to flush destination file" : "unable to close destination file",
            current_path_,
            flush_failed ? "destination_flush" : "destination_close",
            native_code
        );
    }
    if (checked && current_has_mode_) {
        check_active();
        if (!path_utils::set_path_mode(current_path_, current_mode_)) {
            const int native_code = errno;
            throw transfer_io_failure(
                RpcErrorCode::FileWriteFailed,
                "unable to set destination file mode",
                current_path_,
                "destination_mode",
                native_code
            );
        }
    }
}

void ImportWriter::check_active() const {
    if (finished_) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer writer already finished");
    }
    check_stop(plan_.stop);
}

void ImportWriter::commit_current_root() {
    if (!has_current_root_) {
        return;
    }
    finalize_directories(current_root_);
    has_current_root_ = false;
    committed_roots_.push_back(wire_path(
        plan_.root_paths[current_root_],
        plan_.filename_encoding,
        RpcErrorCode::TransferDestinationUnsupported
    ));
}

void ImportWriter::begin_root(std::uint32_t root_index, const std::string& name) {
    check_active();
    if (entry_phase_ != EntryPhase::None || current_file_ != nullptr) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer root changed during an entry");
    }
    if (root_index >= plan_.root_paths.size()) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer referenced an unknown root");
    }
    if (roots_started_[root_index]) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer root started twice");
    }
    if (root_index >= plan_.accept.root_plan.size() || plan_.accept.root_plan[root_index] != name) {
        throw TransferFailure(
            RpcErrorCode::BadRequest,
            "transfer root name does not match the plan"
        );
    }
    const std::string position = entry_location(plan_.root_paths[root_index]);
    for (std::size_t i = 0U; i < roots_started_.size(); ++i) {
        if (roots_started_[i] && paths_overlap(position, entry_location(plan_.root_paths[i]))) {
            throw TransferFailure(
                RpcErrorCode::TransferDestinationExists,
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
    transfer_filesystem::replace_existing_path(
        path,
        plan_.authorizer,
        [this](const std::string&) { check_active(); },
        &plan_.limits
    );
}

void ImportWriter::begin_entry(const remote_exec::wire::EntryStart& entry) {
    check_active();
    if (entry_phase_ != EntryPhase::None || current_file_ != nullptr) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer entry already open");
    }
    const std::size_t index = entry.root_index;
    if (index >= plan_.root_paths.size() || !roots_started_[index] || !has_current_root_
        || index != current_root_) {
        throw TransferFailure(
            RpcErrorCode::BadRequest,
            "transfer entry referenced an inactive root"
        );
    }
    transfer_path_limit(plan_.limits, entry.rel_path);
    if (accepted_entries_ >= plan_.limits.max_entries)
        throw TransferFailure(
            RpcErrorCode::TransferLimitExceeded,
            "transfer exceeds transfer_limits.max_entries",
            "limit_resource",
            "max_entries"
        );
    if (transfer_filesystem::is_absolute_path(entry.rel_path)) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer entry path must be relative");
    }
    // Validate and convert every incoming name before any destination mutation.
    // Seen/replace keys use native bytes, never the UTF-8 presentation spelling.
    const std::string native_relative =
        native_path(path_key(entry.rel_path), plan_.filename_encoding);
    std::string symlink_target;
    if (entry.kind == remote_exec::wire::EntryKind::Symlink) {
        if (!entry.symlink_target.has)
            throw TransferFailure(RpcErrorCode::BadRequest, "symlink entry is missing a target");
        symlink_target = native_path(entry.symlink_target.value, plan_.filename_encoding);
    }
    const std::string rel = entry_key(index, native_relative);
    std::set<std::string>& written = written_[index];
    if (written.find(rel) != written.end()) {
        throw TransferFailure(
            RpcErrorCode::TransferDestinationExists,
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
    current_written_ = 0U;
    current_has_mode_ = entry.mode.has;
    current_mode_ = entry.mode.has ? entry.mode.value : 0U;

    if (entry.kind == remote_exec::wire::EntryKind::Directory) {
        if (path_exists_no_follow(path) && !is_directory_no_follow(path)) {
            path_utils::PathMetadata existing;
            (void)path_utils::path_metadata_no_follow(path, &existing);
            if (plan_.overwrite == TransferOverwrite::Fail
                || (!existing.is_symlink && plan_.overwrite != TransferOverwrite::Replace)) {
                throw TransferFailure(
                    RpcErrorCode::TransferDestinationExists,
                    "destination entry `" + path + "` conflicts with an existing entry"
                );
            }
            remove_existing(path);
        } else if (path_exists_no_follow(path) && plan_.overwrite == TransferOverwrite::Fail) {
            throw TransferFailure(
                RpcErrorCode::TransferDestinationExists,
                "destination entry `" + path + "` already exists"
            );
        }
        check_active();
        if (!path_exists_no_follow(path)) {
            modified_ = true;
        }
        transfer_filesystem::make_directory_if_missing(path);
    } else if (entry.kind == remote_exec::wire::EntryKind::File) {
        path_utils::PathMetadata existing;
        if (path_utils::path_metadata_no_follow(path, &existing)) {
            if (plan_.overwrite == TransferOverwrite::Fail) {
                throw TransferFailure(
                    RpcErrorCode::TransferDestinationExists,
                    "destination entry `" + path + "` already exists"
                );
            }
            if (existing.is_symlink) {
                remove_existing(path);
            } else if (existing.is_directory) {
                if (plan_.overwrite != TransferOverwrite::Replace) {
                    throw TransferFailure(
                        RpcErrorCode::TransferDestinationExists,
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
            const int native_code = errno;
            throw transfer_io_failure(
                RpcErrorCode::FileWriteFailed,
                "unable to create destination file",
                path,
                "destination_open",
                native_code
            );
        }
    } else {
        if (path_exists_no_follow(path)) {
            if (plan_.overwrite == TransferOverwrite::Fail
                || (is_directory_no_follow(path)
                    && plan_.overwrite != TransferOverwrite::Replace)) {
                throw TransferFailure(
                    RpcErrorCode::TransferDestinationExists,
                    "destination entry `" + path + "` already exists"
                );
            }
            remove_existing(path);
        }
        check_active();
        modified_ = true;
        if (!path_utils::create_symlink(symlink_target, path)) {
            throw TransferFailure(
                RpcErrorCode::TransferDestinationUnsupported,
                "destination symlink `" + path + "` is not supported on this host"
            );
        }
    }
    ++accepted_entries_;
    // Entry keys, seen sets and pending modes share the admitted entry budget.
    if (!rel.empty())
        names_->remember(path);
    written.insert(entry_key(index, rel));
    entry_phase_ = entry.kind == remote_exec::wire::EntryKind::Directory ? EntryPhase::Directory
                   : entry.kind == remote_exec::wire::EntryKind::File    ? EntryPhase::File
                                                                         : EntryPhase::Symlink;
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
                RpcErrorCode::BadRequest,
                "transfer entry traverses an existing destination symlink `" + directory + "`"
            );
        }
        const std::string actual = names_->actual(path_utils::join_path(directory, component));
        if (!key.empty())
            key += '/';
        key += actual;
        directory = path_utils::join_path(directory, actual);
    }
    return key;
}

void ImportWriter::data(const std::vector<std::uint8_t>& bytes) {
    data(ByteView(bytes.data(), bytes.size()));
}
void ImportWriter::validate_data_length(std::uint64_t length) const {
    check_active();
    if (entry_phase_ != EntryPhase::File || current_file_ == nullptr)
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer data has no open file entry");
    if (current_written_ > plan_.limits.max_entry_bytes
        || length > plan_.limits.max_entry_bytes - current_written_)
        throw TransferFailure(
            RpcErrorCode::TransferLimitExceeded,
            "transfer entry exceeds transfer_limits.max_entry_bytes",
            "limit_resource",
            "max_entry_bytes"
        );
    if (bytes_ > plan_.limits.max_archive_bytes || length > plan_.limits.max_archive_bytes - bytes_)
        throw TransferFailure(
            RpcErrorCode::TransferLimitExceeded,
            "transfer archive byte limit exceeded",
            "limit_resource",
            "max_archive_bytes"
        );
}
void ImportWriter::data(const OwnedBytes& bytes) {
    validate_data_length(bytes.size());
    bytes.for_each([this](ByteView part) { data(part); });
}
void ImportWriter::data(ByteView bytes) {
    check_active();
    if (entry_phase_ != EntryPhase::File || current_file_ == nullptr) {
        throw TransferFailure(
            RpcErrorCode::BadRequest,
            "transfer data arrived without a file entry"
        );
    }
    if (current_written_ > plan_.limits.max_entry_bytes
        || bytes.size > plan_.limits.max_entry_bytes - current_written_)
        throw TransferFailure(
            RpcErrorCode::TransferLimitExceeded,
            "transfer entry exceeds transfer_limits.max_entry_bytes",
            "limit_resource",
            "max_entry_bytes"
        );
    if (bytes_ > plan_.limits.max_archive_bytes
        || bytes.size > plan_.limits.max_archive_bytes - bytes_) {
        throw TransferFailure(
            RpcErrorCode::TransferLimitExceeded,
            "transfer exceeds transfer_limits.max_archive_bytes",
            "limit_resource",
            "max_archive_bytes"
        );
    }
    std::size_t offset = 0U;
    while (offset < bytes.size) {
        check_active();
        errno = 0;
        const std::size_t accepted = std::fwrite(
            bytes.data + offset,
            1U,
            stdio_retry::write_batch_size(bytes.size - offset),
            current_file_
        );
        current_written_ += static_cast<std::uint64_t>(accepted);
        bytes_ += static_cast<std::uint64_t>(accepted);
        offset += accepted;
        if (std::ferror(current_file_)) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
            if (errno == EINTR) {
                std::clearerr(current_file_);
                continue;
            }
#endif
        }
        if (accepted == 0U || std::ferror(current_file_)) {
            const int native_code = errno;
            throw transfer_io_failure(
                RpcErrorCode::FileWriteFailed,
                "unable to write destination file",
                current_path_,
                "destination_write",
                native_code
            );
        }
    }
}

void ImportWriter::end_entry() {
    check_active();
    if (entry_phase_ == EntryPhase::None) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer entry ended without starting");
    }
    if (entry_phase_ == EntryPhase::File) {
        close_current(true);
    }
    if (entry_phase_ == EntryPhase::Directory) {
        PendingDirectory pending;
        pending.path = current_path_;
        pending.mode.has = current_has_mode_;
        pending.mode.value = current_mode_;
        pending.depth =
            static_cast<std::size_t>(std::count(current_rel_.begin(), current_rel_.end(), '/'))
            + (current_rel_.empty() ? 0U : 1U);
        pending_directories_[current_root_].push_back(pending);
    } else {
        ++entries_;
        ++files_;
    }
    entry_phase_ = EntryPhase::None;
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
            transfer_filesystem::list_directory_entries(
                directory,
                [this](const std::string&) { check_active(); },
                &plan_.limits
            );
        for (std::size_t i = 0U; i < children.size(); ++i) {
            check_active();
            const std::string child = transfer_filesystem::join_path(directory, children[i].name);
            std::string rel = child.substr(root.size());
            while (!rel.empty() && path_utils::is_separator(rel[0])) {
                rel.erase(0U, 1U);
            }
            const char separator = path_utils::native_separator();
            if (separator != '/')
                std::replace(rel.begin(), rel.end(), separator, '/');
            if (written.find(rel) == written.end()) {
                remove_existing(child);
            } else if (is_directory_no_follow(child)) {
                stack.push_back(child);
            }
        }
    }
}

void ImportWriter::finalize_directories(std::size_t index, bool best_effort) {
    auto& pending = pending_directories_[index];
    std::stable_sort(
        pending.begin(),
        pending.end(),
        [](const PendingDirectory& left, const PendingDirectory& right) {
            return left.depth < right.depth;
        }
    );
    while (!pending.empty()) {
        if (best_effort && plan_.stop && plan_.stop->stopped())
            return;
        if (!best_effort)
            check_active();
        const auto directory = pending.back();
        if (directory.mode.has) {
            if (plan_.authorizer) {
                try {
                    plan_.authorizer(directory.path);
                } catch (...) {
                    if (!best_effort)
                        throw;
                    pending.pop_back();
                    continue;
                }
            }
            if (plan_.stop && plan_.stop->stopped()) {
                if (best_effort)
                    return;
                check_active();
            }
            modified_ = true;
            if (!path_utils::set_path_mode(directory.path, directory.mode.value)) {
                const int native_code = errno;
                const auto failure = transfer_io_failure(
                    RpcErrorCode::FileWriteFailed,
                    "unable to set destination directory mode",
                    directory.path,
                    "destination_mode",
                    native_code
                );
                if (!best_effort)
                    throw failure;
                remote_exec::wire::TransferWarning warning;
                warning.code = "transfer_directory_mode_cleanup_failed";
                warning.message = failure.what();
                append_transfer_warning(warnings_, warning);
                pending.pop_back();
                continue;
            }
        }
        ++directories_;
        ++entries_;
        pending.pop_back();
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
    complete.warnings = warnings_;
    return complete;
}

remote_exec::wire::TransferComplete ImportWriter::finish() {
    check_active();
    if (entry_phase_ != EntryPhase::None || current_file_ != nullptr) {
        throw TransferFailure(RpcErrorCode::BadRequest, "transfer ended during an open entry");
    }
    if (std::find(roots_started_.begin(), roots_started_.end(), false) != roots_started_.end()) {
        throw TransferFailure(
            RpcErrorCode::BadRequest,
            "transfer ended before every source root arrived"
        );
    }
    if (plan_.overwrite == TransferOverwrite::Replace) {
        for (std::size_t i = 0U; i < plan_.root_paths.size(); ++i) {
            check_active();
            remove_unwritten(plan_.root_paths[i], written_[i]);
            finalize_directories(i);
            committed_roots_.push_back(wire_path(
                plan_.root_paths[i],
                plan_.filename_encoding,
                RpcErrorCode::TransferDestinationUnsupported
            ));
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
        entry_phase_ = EntryPhase::None;
        // An ordinary failure preserves the first cause while restoring modes
        // best-effort. Cancellation never starts additional mode operations.
        for (std::size_t i = 0U; i < pending_directories_.size(); ++i)
            finalize_directories(i, true);
        terminal_state_ = modified_ ? remote_exec::wire::DestinationState::Partial
                                    : remote_exec::wire::DestinationState::Unchanged;
        finished_ = true;
    }
    return summary(terminal_state_);
}

} // namespace transfer_stream
