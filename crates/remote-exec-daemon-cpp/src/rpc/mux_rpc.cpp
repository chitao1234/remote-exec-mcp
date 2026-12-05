#include "rpc/mux_rpc.h"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>

#include "core/blocking_pool.h"
#include "core/common.h"
#include "core/logging.h"
#include "core/stdio_retry.h"
#include "image/image_ops.h"
#include "patch/patch_engine.h"
#include "platform/platform.h"
#include "policy/file_ops.h"
#include "policy/path_authority.h"
#include "rpc/error_context.h"
#include "rpc/file_request_utils.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"

using remote_exec::contract::RpcErrorCode;

namespace {

constexpr std::uint64_t MAX_FILE_WRITE_BYTES = 4U * 1024U * 1024U;
constexpr std::uint64_t MAX_FILE_EDIT_SOURCE_BYTES = 4U * 1024U * 1024U;

class ImageResponseProducer : public MuxRpc::Result::Producer {
public:
    ImageResponseProducer(
        ImageReadResult image,
        const remote_exec::wire::ImageReadComplete& metadata,
        std::string path,
        std::uint16_t minor
    )
        : source_(std::move(image.source)),
          terminal_(
              mux_session_detail::encode_message<
                  remote_exec::contract::MessageKind::ImageReadComplete>(metadata, minor)
                  .take_envelope(minor)
          ),
          path_(std::move(path)), remaining_(source_->length), minor_(minor) {}
    const char* operation() const override { return "image_read"; }
    MuxRpc::Result::Chunk next(std::size_t max_bytes) override {
        if (remaining_) {
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(
                remaining_,
                max_bytes > terminal_.retained_size() + 16U
                    ? max_bytes - terminal_.retained_size() - 16U
                    : 0U
            ));
            if (!count)
                throw std::invalid_argument("image response read size is zero");
            std::vector<std::uint8_t> bytes(count);
            errno = 0;
            const auto received = stdio_retry::fread_some(
                source_->file.get(),
                reinterpret_cast<char*>(bytes.data()),
                count
            );
            const auto saved_error = errno;
            if (received != count) {
                const bool read_failed = std::ferror(source_->file.get()) != 0;
                const int native_code = read_failed ? saved_error : 0;
                throw ImageFailure(
                    file_io_error_code(native_code, RpcErrorCode::FileReadFailed),
                    native_code ? errno_error::message_from_errno(native_code) : std::string(),
                    path_,
                    native_code,
                    read_failed ? "" : "source_truncated",
                    source_->length - remaining_ + received,
                    true
                )
                    .with_fact("phase", "read");
            }
            remaining_ -= count;
            auto frames = mux_session_detail::EncodedMessage::raw_data(std::move(bytes))
                              .take_envelope(minor_);
            if (!remaining_)
                frames.append(std::move(terminal_));
            return {std::move(frames), remaining_ == 0U, {}};
        }
        return {std::move(terminal_), true, {}};
    }

private:
    std::shared_ptr<RpcFileSource> source_;
    OwnedBytes terminal_;
    std::string path_;
    std::uint64_t remaining_;
    std::uint16_t minor_;
};

class TextReadProducer : public MuxRpc::Result::Producer {
public:
    TextReadProducer(std::unique_ptr<FileReadStream> source, std::uint16_t minor)
        : source_(std::move(source)), minor_(minor) {}
    const char* operation() const override { return "file_read"; }
    MuxRpc::Result::Chunk next(std::size_t) override {
        try {
            std::string bytes;
            if (source_->next(&bytes))
                return {
                    mux_session_detail::EncodedMessage::raw_data(std::move(bytes))
                        .take_envelope(minor_),
                    false
                };
            const auto& summary = source_->completion();
            remote_exec::wire::FileReadComplete response;
            response.lines_returned = summary.lines_returned;
            response.total_lines.has = summary.has_total_lines;
            response.total_lines.value = summary.total_lines;
            response.eof = summary.eof;
            return {
                mux_session_detail::encode_message<
                    remote_exec::contract::MessageKind::FileReadComplete>(response, minor_)
                    .take_envelope(minor_),
                true
            };
        } catch (...) {
            return {
                OwnedBytes(),
                true,
                std::unique_ptr<RpcFailure>(new RpcFailure(rpc_failure(std::current_exception())))
            };
        }
    }

private:
    std::unique_ptr<FileReadStream> source_;
    std::uint16_t minor_;
};

struct WorkerReleasedProducer {
    std::shared_ptr<MuxRpc::Result::Producer> source;
    BlockingPool* pool;
    ~WorkerReleasedProducer() {
        const auto held = std::move(source);
        // The final owner may be a discarded loop callback. Cleanup remains
        // accepted even when ordinary pool capacity is full or shutdown began.
        // A false result means all workers have stopped: teardown is quiescent.
        (void)pool->post_cleanup([held]() {});
    }
};

MuxRpc::Result make_error(
    RpcErrorCode code,
    const std::string& message,
    std::uint16_t minor,
    const std::vector<std::string>& updated_paths = {},
    const PatchDiagnostic* patch = nullptr
) {
    auto error = rpc_failure(code, message);
    if (!updated_paths.empty()) {
        std::vector<remote_exec::id_tlv::ExtensionValue> paths;
        paths.reserve(updated_paths.size());
        for (const auto& path : updated_paths)
            paths.push_back(remote_exec::id_tlv::ExtensionValue::string(path));
        error.details.set("updated_paths", remote_exec::id_tlv::ExtensionValue::array(paths));
    }
    if (patch) {
        using remote_exec::id_tlv::ExtensionValue;
        error.details.set("reason", ExtensionValue::string(wire_value(patch->reason)));
        if (!patch->path.empty())
            error.details.set("path", ExtensionValue::string(patch->path));
        if (patch->hunk)
            error.details.set("hunk", ExtensionValue::uint(patch->hunk));
    }
    return MuxRpc::Result::failure(error, minor);
}

} // namespace

void MuxRpc::Result::defer_cleanup(BlockingPool* pool) {
    if (!producer_ || !pool)
        return;
    const auto owner = std::make_shared<WorkerReleasedProducer>();
    owner->source = std::move(producer_);
    owner->pool = pool;
    producer_ = std::shared_ptr<Producer>(owner, owner->source.get());
}

MuxRpc::MuxRpc(
    const DaemonConfig& config,
    const AppMetadata& metadata,
    const PathResolutionContext& paths
)
    : target_(config.target),
      daemon_id_(config.daemon_id.empty() ? config.target : config.daemon_id),
      daemon_instance_id_(metadata.daemon_instance_id), hostname_(metadata.hostname),
      capabilities_(metadata.capabilities), allow_apply_patch_(config.allow_apply_patch),
      yield_time_(config.yield_time), paths_(paths), text_decode_(), patch_options_() {
    text_decode_.allow_encoding_autodetect =
        config.experimental_apply_patch_target_encoding_autodetect;
    patch_options_.allow_encoding_autodetect =
        config.experimental_apply_patch_target_encoding_autodetect;
}

MuxRpc::Result MuxRpc::dispatch(
    remote_exec::contract::MessageKind request_kind,
    const OwnedBytes& body,
    std::uint16_t minor
) const {
    if (request_kind == remote_exec::contract::MessageKind::FileReadRequest) {
        remote_exec::wire::FileReadRequest request;
        std::string error;
        if (!mux_session_detail::decode_message<
                remote_exec::contract::MessageKind::FileReadRequest>(
                request_kind,
                body,
                &request,
                minor,
                &error
            )) {
            return make_error(RpcErrorCode::BadRequest, error, minor);
        }
        return file_read(request, minor);
    }
    if (request_kind == remote_exec::contract::MessageKind::FileEditRequest) {
        remote_exec::id_tlv::FileEditRequestView request;
        std::string error;
        // Borrowed fields never escape this synchronous worker call. Keep any
        // required flattening allocation alive until the backend returns.
        auto flattened = body.contiguous() ? OwnedBytes() : OwnedBytes(body.flatten());
        const auto bytes = body.contiguous() ? body.front() : flattened.front();
        if (!remote_exec::id_tlv::decode_view(bytes, &request, minor, &error))
            return make_error(RpcErrorCode::BadRequest, error, minor);
        return file_edit(request, minor);
    }
    if (request_kind == remote_exec::contract::MessageKind::ImageReadRequest) {
        remote_exec::wire::ImageReadRequest request;
        std::string error;
        if (!mux_session_detail::decode_message<
                remote_exec::contract::MessageKind::ImageReadRequest>(
                request_kind,
                body,
                &request,
                minor,
                &error
            )) {
            return make_error(RpcErrorCode::BadRequest, error, minor);
        }
        return image_read(request, minor);
    }
    if (request_kind == remote_exec::contract::MessageKind::PatchApplyRequest) {
        remote_exec::id_tlv::PatchApplyRequestView request;
        std::string error;
        auto flattened = body.contiguous() ? OwnedBytes() : OwnedBytes(body.flatten());
        const auto bytes = body.contiguous() ? body.front() : flattened.front();
        if (!remote_exec::id_tlv::decode_view(bytes, &request, minor, &error))
            return make_error(RpcErrorCode::BadRequest, error, minor);
        return patch_apply(request, minor);
    }

    return make_error(RpcErrorCode::BadRequest, "unexpected mux request kind", minor);
}

remote_exec::wire::TargetInfoResponse MuxRpc::target_info(bool supports_transcript_sink) const {
    remote_exec::wire::TargetInfoResponse info;
    info.target = target_;
    info.daemon_id = daemon_id_;
    info.daemon_instance_id = daemon_instance_id_;
    info.identity.daemon_version = REMOTE_EXEC_CPP_VERSION;
    info.identity.hostname = hostname_;
    info.identity.platform = platform::platform_name();
    info.identity.arch = platform::arch_name();
    info.capabilities.supports_exec = capabilities_.supports_exec;
    info.capabilities.supports_apply_patch = capabilities_.supports_apply_patch;
    info.capabilities.supports_pty = capabilities_.supports_pty;
    info.capabilities.supports_port_forward = capabilities_.supports_port_forward;
    info.capabilities.supports_file_tools = capabilities_.supports_file_tools;
    info.capabilities.supports_transfer.has = true;
    info.capabilities.supports_transfer.value = true;
    info.supports_image_read = capabilities_.supports_image_read;
    info.supports_transcript_sink = supports_transcript_sink;
    info.supports_transfer_compression = capabilities_.supports_transfer_compression;
    const auto bucket = [](const YieldTimeOperationConfig& config) {
        remote_exec::wire::ExecYieldTime value;
        value.default_ms = config.default_ms;
        value.min_ms = config.min_ms;
        value.max_ms = config.max_ms;
        return value;
    };
    info.exec_yield_policy.exec_command = bucket(yield_time_.exec_command);
    info.exec_yield_policy.write_stdin_poll = bucket(yield_time_.write_stdin_poll);
    info.exec_yield_policy.write_stdin_input = bucket(yield_time_.write_stdin_input);
    return info;
}

MuxRpc::Result MuxRpc::file_read(
    const remote_exec::wire::FileReadRequest& request,
    std::uint16_t minor
) const {
    try {
        FileReadRequestSpec spec;
        spec.path = request.path;
        spec.has_offset = request.offset.has;
        spec.offset = request.offset.value;
        spec.limit = request.limit;
        spec.max_bytes = UINT64_MAX;
        spec.encoding = request.encoding.has ? request.encoding.value : std::string();
        return Result::produced(
            std::make_shared<TextReadProducer>(open_file_read(paths_, text_decode_, spec), minor)
        );
    } catch (...) {
        auto error = rpc_failure(std::current_exception());
        attach_error_path(error, request.path);
        return Result::failure(error, minor);
    }
}

std::unique_ptr<FileWriteStream> MuxRpc::open_file_write(
    const remote_exec::wire::FileWriteStart& request
) const {
    return ::open_file_write(
        paths_,
        text_decode_,
        request.path,
        MAX_FILE_WRITE_BYTES,
        request.content_bytes,
        request.encoding.has ? request.encoding.value : std::string()
    );
}

MuxRpc::Result MuxRpc::file_edit(
    const remote_exec::id_tlv::FileEditRequestView& request,
    std::uint16_t minor
) const {
    try {
        FileEditRequestSpec spec;
        spec.path.assign(reinterpret_cast<const char*>(request.path.data), request.path.size);
        spec.old_string = TextView(
            reinterpret_cast<const char*>(request.old_string.data),
            request.old_string.size
        );
        spec.new_string = TextView(
            reinterpret_cast<const char*>(request.new_string.data),
            request.new_string.size
        );
        spec.replace_all = request.replace_all;
        spec.max_bytes = MAX_FILE_EDIT_SOURCE_BYTES;
        spec.encoding.assign(
            request.encoding.has ? std::string(
                                       reinterpret_cast<const char*>(request.encoding.value.data),
                                       request.encoding.value.size
                                   )
                                 : std::string()
        );
        const FileEditOutcome outcome = edit_file_text(paths_, text_decode_, spec);

        remote_exec::wire::FileEditResponse response;
        response.replacements = outcome.replacements;
        response.line_count = outcome.line_count;
        return Result::success<remote_exec::contract::RpcOperation::FileEdit>(response, minor);
    } catch (...) {
        auto error = rpc_failure(std::current_exception());
        attach_error_path(
            error,
            std::string(reinterpret_cast<const char*>(request.path.data), request.path.size)
        );
        return Result::failure(error, minor);
    }
}

MuxRpc::Result MuxRpc::image_read(
    const remote_exec::wire::ImageReadRequest& request,
    std::uint16_t minor
) const {
    try {
        const std::string workdir = request.workdir.has ? request.workdir.value : std::string();
        const PathAuthority authority(paths_);
        const std::string base = resolve_typed_workdir(paths_, workdir);
        const std::string path = authority.resolve_from(base, request.path, SANDBOX_READ);
        ImageReadResult image = read_image_original(authority, path);

        remote_exec::wire::ImageReadComplete metadata;
        metadata.mime_type = std::move(image.mime_type);
        metadata.detail = request.detail;
        return Result::produced(
            std::make_shared<ImageResponseProducer>(std::move(image), metadata, path, minor)
        );
    } catch (...) {
        auto error = rpc_failure(std::current_exception());
        attach_error_path(error, request.path);
        return Result::failure(error, minor);
    }
}

MuxRpc::Result MuxRpc::patch_apply(
    const remote_exec::id_tlv::PatchApplyRequestView& request,
    std::uint16_t minor
) const {
    if (!allow_apply_patch_) {
        return make_error(RpcErrorCode::PatchDisabled, "", minor);
    }
    try {
        const std::string workdir =
            request.workdir.has ? std::string(
                                      reinterpret_cast<const char*>(request.workdir.value.data),
                                      request.workdir.value.size
                                  )
                                : std::string();
        const std::string resolved_workdir = resolve_typed_workdir(paths_, workdir);
        const PathAuthority authority(paths_);
        PatchApplyOptions options = patch_options_;
        if (request.encoding.has) {
            options.encoding.assign(
                reinterpret_cast<const char*>(request.encoding.value.data),
                request.encoding.value.size
            );
            (void)request_text_encoding(options.encoding);
        }
        const PatchApplyResult applied = apply_patch_view_with_options(
            resolved_workdir,
            TextView(reinterpret_cast<const char*>(request.patch.data), request.patch.size),
            &authority,
            paths_.windows_posix_root,
            options
        );
        remote_exec::wire::PatchApplyResponse response;
        response.output = applied.output;
        response.daemon_instance_id.has = true;
        response.daemon_instance_id.value = daemon_instance_id_;
        response.updated_paths = applied.updated_paths;
        if (!applied.environment_id.empty()) {
            response.environment_id.has = true;
            response.environment_id.value = applied.environment_id;
        }
        return Result::success<remote_exec::contract::RpcOperation::PatchApply>(response, minor);
    } catch (const SandboxError&) {
        return Result::failure(rpc_failure(std::current_exception()), minor);
    } catch (const FileFailure&) {
        return Result::failure(rpc_failure(std::current_exception()), minor);
    } catch (const PatchDiagnostic& error) {
        return make_error(RpcErrorCode::PatchFailed, "", minor, error.updated_paths(), &error);
    } catch (const PatchApplyPartialError& error) {
        return make_error(
            error.limit_exceeded() ? RpcErrorCode::PatchLimitExceeded : RpcErrorCode::PatchFailed,
            "",
            minor,
            error.updated_paths()
        );
    } catch (const PatchLimitError& error) {
        return make_error(RpcErrorCode::PatchLimitExceeded, "", minor);
    } catch (const std::exception& error) {
        REMOTE_EXEC_CPP_LOG(LOG_DEBUG, "patch_apply", error.what());
        return make_error(RpcErrorCode::PatchFailed, "", minor);
    }
}
