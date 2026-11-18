#include "rpc/mux_rpc.h"

#include <exception>
#include <string>
#include <utility>

#include "core/common.h"
#include "core/logging.h"
#include "image/image_ops.h"
#include "patch/patch_engine.h"
#include "platform/platform.h"
#include "policy/file_ops.h"
#include "policy/path_authority.h"
#include "rpc/file_request_utils.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"

namespace {

MuxRpc::Result make_error(
    const char* wire,
    const std::string& message,
    std::uint16_t minor,
    const std::vector<std::string>& updated_paths = {}
) {
    remote_exec::wire::Error error;
    const remote_exec::contract::ErrorSpec* spec = remote_exec::contract::error_spec_by_wire(wire);
    if (spec == nullptr) {
        spec = remote_exec::contract::error_spec_by_wire("internal_error");
    }
    error.kind = remote_exec::contract::error_kind_name(spec->kind);
    error.code = spec->wire;
    error.message = message;
    error.retryable = spec->retryable;
    if (!updated_paths.empty()) {
        std::vector<remote_exec::id_tlv::ExtensionValue> paths;
        for (const auto& path : updated_paths)
            paths.push_back(remote_exec::id_tlv::ExtensionValue::string(path));
        error.details.set("updated_paths", remote_exec::id_tlv::ExtensionValue::array(paths));
    }
    return MuxRpc::Result::failure(error, minor);
}

} // namespace

MuxRpc::MuxRpc(
    const DaemonConfig& config,
    const AppMetadata& metadata,
    const AppSandboxState& sandbox
)
    : target_(config.target),
      daemon_id_(config.daemon_id.empty() ? config.target : config.daemon_id),
      daemon_instance_id_(metadata.daemon_instance_id), hostname_(metadata.hostname),
      capabilities_(metadata.capabilities), allow_apply_patch_(config.allow_apply_patch),
      yield_time_(config.yield_time), windows_posix_root_(config.windows_posix_root),
      paths_(config.default_workdir, config.windows_posix_root, sandbox.active()), text_decode_(),
      patch_options_() {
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
        if (!mux_session_detail::decode_message<remote_exec::contract::RpcTraits<
                remote_exec::contract::RpcOperation::FileRead>::kRequestKind>(
                request_kind,
                body,
                &request,
                minor,
                &error
            )) {
            return make_error("bad_request", error, minor);
        }
        return file_read(request, minor);
    }
    if (request_kind == remote_exec::contract::MessageKind::FileWriteRequest) {
        remote_exec::wire::FileWriteRequest request;
        std::string error;
        if (!mux_session_detail::decode_message<remote_exec::contract::RpcTraits<
                remote_exec::contract::RpcOperation::FileWrite>::kRequestKind>(
                request_kind,
                body,
                &request,
                minor,
                &error
            )) {
            return make_error("bad_request", error, minor);
        }
        return file_write(request, minor);
    }
    if (request_kind == remote_exec::contract::MessageKind::FileEditRequest) {
        remote_exec::wire::FileEditRequest request;
        std::string error;
        if (!mux_session_detail::decode_message<remote_exec::contract::RpcTraits<
                remote_exec::contract::RpcOperation::FileEdit>::kRequestKind>(
                request_kind,
                body,
                &request,
                minor,
                &error
            )) {
            return make_error("bad_request", error, minor);
        }
        return file_edit(request, minor);
    }
    if (request_kind == remote_exec::contract::MessageKind::ImageReadRequest) {
        remote_exec::wire::ImageReadRequest request;
        std::string error;
        if (!mux_session_detail::decode_message<remote_exec::contract::RpcTraits<
                remote_exec::contract::RpcOperation::ImageRead>::kRequestKind>(
                request_kind,
                body,
                &request,
                minor,
                &error
            )) {
            return make_error("bad_request", error, minor);
        }
        return image_read(request, minor);
    }
    if (request_kind == remote_exec::contract::MessageKind::PatchApplyRequest) {
        remote_exec::wire::PatchApplyRequest request;
        std::string error;
        if (!mux_session_detail::decode_message<remote_exec::contract::RpcTraits<
                remote_exec::contract::RpcOperation::PatchApply>::kRequestKind>(
                request_kind,
                body,
                &request,
                minor,
                &error
            )) {
            return make_error("bad_request", error, minor);
        }
        return patch_apply(request, minor);
    }
    return make_error("bad_request", "unexpected mux request kind", minor);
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
        spec.max_bytes = request.max_bytes;
        const FileReadOutcome outcome = read_file_text(paths_, text_decode_, spec);

        remote_exec::wire::FileReadResponse response;
        response.output = outcome.output;
        response.lines_returned = outcome.lines_returned;
        response.total_lines = outcome.total_lines;
        response.eof = outcome.eof;
        return Result::success<remote_exec::contract::RpcOperation::FileRead>(response, minor);
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what(), minor);
    } catch (const FileFailure& failure) {
        return make_error(file_error_code_name(failure.code), failure.what(), minor);
    } catch (const std::exception& error) {
        return make_error("internal_error", error.what(), minor);
    }
}

MuxRpc::Result MuxRpc::file_write(
    const remote_exec::wire::FileWriteRequest& request,
    std::uint16_t minor
) const {
    try {
        FileWriteRequestSpec spec;
        spec.path = request.path;
        spec.content = request.content;
        spec.max_bytes = request.max_bytes;
        const FileWriteOutcome outcome = write_file_text(paths_, text_decode_, spec);

        remote_exec::wire::FileWriteResponse response;
        response.created = outcome.created;
        response.line_count = outcome.line_count;
        return Result::success<remote_exec::contract::RpcOperation::FileWrite>(response, minor);
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what(), minor);
    } catch (const FileFailure& failure) {
        return make_error(file_error_code_name(failure.code), failure.what(), minor);
    } catch (const std::exception& error) {
        return make_error("internal_error", error.what(), minor);
    }
}

MuxRpc::Result MuxRpc::file_edit(
    const remote_exec::wire::FileEditRequest& request,
    std::uint16_t minor
) const {
    try {
        FileEditRequestSpec spec;
        spec.path = request.path;
        spec.old_string = request.old_string;
        spec.new_string = request.new_string;
        spec.replace_all = request.replace_all;
        spec.max_bytes = request.max_bytes;
        const FileEditOutcome outcome = edit_file_text(paths_, text_decode_, spec);

        remote_exec::wire::FileEditResponse response;
        response.replacements = outcome.replacements;
        response.line_count = outcome.line_count;
        return Result::success<remote_exec::contract::RpcOperation::FileEdit>(response, minor);
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what(), minor);
    } catch (const FileFailure& failure) {
        return make_error(file_error_code_name(failure.code), failure.what(), minor);
    } catch (const std::exception& error) {
        return make_error("internal_error", error.what(), minor);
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

        remote_exec::wire::ImageReadResponse response;
        response.mime_type = std::move(image.mime_type);
        response.bytes = std::move(image.bytes);
        if (request.detail.has) {
            response.detail.has = true;
            response.detail.value = request.detail.value;
        }
        return Result::success_owned<remote_exec::contract::RpcOperation::ImageRead>(
            std::move(response),
            minor
        );
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what(), minor);
    } catch (const ImageFailure& failure) {
        return make_error(image_error_code_name(failure.code), failure.what(), minor);
    } catch (const std::exception& error) {
        return make_error("internal_error", error.what(), minor);
    }
}

MuxRpc::Result MuxRpc::patch_apply(
    const remote_exec::wire::PatchApplyRequest& request,
    std::uint16_t minor
) const {
    if (!allow_apply_patch_) {
        return make_error("patch_disabled", "apply_patch is disabled by daemon config", minor);
    }
    try {
        const std::string workdir = request.workdir.has ? request.workdir.value : std::string();
        const std::string resolved_workdir = resolve_typed_workdir(paths_, workdir);
        const PathAuthority authority(paths_);
        const PatchApplyResult applied = apply_patch_with_options(
            resolved_workdir,
            request.patch,
            &authority,
            windows_posix_root_,
            patch_options_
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
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what(), minor);
    } catch (const PatchApplyPartialError& error) {
        std::string message = error.what();
        message += "\nPartial success. Updated the following files:\n";
        for (const auto& path : error.updated_paths())
            message += path + "\n";
        return make_error(
            error.limit_exceeded() ? "patch_limit_exceeded" : "patch_failed",
            message,
            minor,
            error.updated_paths()
        );
    } catch (const PatchLimitError& error) {
        return make_error("patch_limit_exceeded", error.what(), minor);
    } catch (const std::exception& error) {
        return make_error("patch_failed", error.what(), minor);
    }
}
