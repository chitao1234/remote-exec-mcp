#include "rpc/mux_rpc.h"

#include <exception>
#include <string>

#include "codec/base64_codec.h"
#include "core/common.h"
#include "core/logging.h"
#include "generated/wire_codecs.h"
#include "image/image_ops.h"
#include "patch/patch_engine.h"
#include "platform/platform.h"
#include "policy/file_ops.h"
#include "rpc/file_request_utils.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"

namespace {

MuxRpc::Result make_error(const char* wire, const std::string& message) {
    MuxRpc::Result result;
    const remote_exec::contract::ErrorSpec* spec = remote_exec::contract::error_spec_by_wire(wire);
    if (spec == nullptr) {
        spec = remote_exec::contract::error_spec_by_wire("internal_error");
    }
    result.error_kind = spec->kind;
    result.code = spec->wire;
    result.message = message;
    result.retryable = spec->retryable;
    return result;
}

} // namespace

MuxRpc::MuxRpc(
    const DaemonConfig& config,
    const AppMetadata& metadata,
    const AppSandboxState& sandbox
)
    : target_(config.target), daemon_instance_id_(metadata.daemon_instance_id),
      hostname_(metadata.hostname), capabilities_(metadata.capabilities),
      allow_apply_patch_(config.allow_apply_patch), windows_posix_root_(config.windows_posix_root),
      paths_(config.default_workdir, config.windows_posix_root, sandbox.active()), text_decode_(),
      patch_options_() {
    text_decode_.allow_encoding_autodetect =
        config.experimental_apply_patch_target_encoding_autodetect;
    patch_options_.allow_encoding_autodetect =
        config.experimental_apply_patch_target_encoding_autodetect;
}

MuxRpc::Result MuxRpc::dispatch(
    remote_exec::contract::MessageKind request_kind,
    const Json& body
) const {
    if (request_kind == remote_exec::contract::MessageKind::TargetInfoRequest) {
        return target_info();
    }
    if (request_kind == remote_exec::contract::MessageKind::FileReadRequest) {
        remote_exec::wire::FileReadRequest request;
        std::string error;
        if (!remote_exec::wire::decode(body, &request, &error)) {
            return make_error("bad_request", error);
        }
        return file_read(request);
    }
    if (request_kind == remote_exec::contract::MessageKind::FileWriteRequest) {
        remote_exec::wire::FileWriteRequest request;
        std::string error;
        if (!remote_exec::wire::decode(body, &request, &error)) {
            return make_error("bad_request", error);
        }
        return file_write(request);
    }
    if (request_kind == remote_exec::contract::MessageKind::FileEditRequest) {
        remote_exec::wire::FileEditRequest request;
        std::string error;
        if (!remote_exec::wire::decode(body, &request, &error)) {
            return make_error("bad_request", error);
        }
        return file_edit(request);
    }
    if (request_kind == remote_exec::contract::MessageKind::ImageReadRequest) {
        remote_exec::wire::ImageReadRequest request;
        std::string error;
        if (!remote_exec::wire::decode(body, &request, &error)) {
            return make_error("bad_request", error);
        }
        return image_read(request);
    }
    if (request_kind == remote_exec::contract::MessageKind::PatchApplyRequest) {
        remote_exec::wire::PatchApplyRequest request;
        std::string error;
        if (!remote_exec::wire::decode(body, &request, &error)) {
            return make_error("bad_request", error);
        }
        return patch_apply(request);
    }
    return make_error("bad_request", "unexpected mux request kind");
}

MuxRpc::Result MuxRpc::target_info() const {
    remote_exec::wire::TargetInfoResponse info;
    info.target = target_;
    info.daemon_instance_id = daemon_instance_id_;
    info.identity.daemon_version = REMOTE_EXEC_CPP_VERSION;
    info.identity.hostname = hostname_;
    info.identity.platform = platform::platform_name();
    info.identity.arch = platform::arch_name();
    info.capabilities.supports_exec = capabilities_.supports_exec;
    info.capabilities.supports_apply_patch = capabilities_.supports_apply_patch;
    info.capabilities.supports_pty = capabilities_.supports_pty;
    info.capabilities.supports_port_forward = capabilities_.supports_port_forward;
    if (capabilities_.port_forward_protocol_version > 0U) {
        remote_exec::wire::PortForwardProtocolVersion version;
        version.value = capabilities_.port_forward_protocol_version;
        info.capabilities.port_forward_protocol_version.has = true;
        info.capabilities.port_forward_protocol_version.value = version;
    }
    if (capabilities_.transfer_stream_protocol_version > 0U) {
        remote_exec::wire::TransferStreamProtocolVersion version;
        version.value = capabilities_.transfer_stream_protocol_version;
        info.capabilities.transfer_stream_protocol_version.has = true;
        info.capabilities.transfer_stream_protocol_version.value = version;
    }
    if (capabilities_.file_tool_protocol_version > 0U) {
        remote_exec::wire::FileToolProtocolVersion version;
        version.value = capabilities_.file_tool_protocol_version;
        info.capabilities.file_tool_protocol_version.has = true;
        info.capabilities.file_tool_protocol_version.value = version;
    }
    info.supports_image_read = capabilities_.supports_image_read;
    info.supports_transfer_compression = capabilities_.supports_transfer_compression;
    Result result;
    result.ok = true;
    result.body = remote_exec::wire::encode(info);
    return result;
}

MuxRpc::Result MuxRpc::file_read(const remote_exec::wire::FileReadRequest& request) const {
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
        Result result;
        result.ok = true;
        result.body = remote_exec::wire::encode(response);
        return result;
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what());
    } catch (const FileFailure& failure) {
        return make_error(file_error_code_name(failure.code), failure.what());
    } catch (const std::exception& error) {
        return make_error("internal_error", error.what());
    }
}

MuxRpc::Result MuxRpc::file_write(const remote_exec::wire::FileWriteRequest& request) const {
    try {
        FileWriteRequestSpec spec;
        spec.path = request.path;
        spec.content = request.content;
        spec.max_bytes = request.max_bytes;
        const FileWriteOutcome outcome = write_file_text(paths_, text_decode_, spec);

        remote_exec::wire::FileWriteResponse response;
        response.created = outcome.created;
        response.line_count = outcome.line_count;
        Result result;
        result.ok = true;
        result.body = remote_exec::wire::encode(response);
        return result;
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what());
    } catch (const FileFailure& failure) {
        return make_error(file_error_code_name(failure.code), failure.what());
    } catch (const std::exception& error) {
        return make_error("internal_error", error.what());
    }
}

MuxRpc::Result MuxRpc::file_edit(const remote_exec::wire::FileEditRequest& request) const {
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
        Result result;
        result.ok = true;
        result.body = remote_exec::wire::encode(response);
        return result;
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what());
    } catch (const FileFailure& failure) {
        return make_error(file_error_code_name(failure.code), failure.what());
    } catch (const std::exception& error) {
        return make_error("internal_error", error.what());
    }
}

MuxRpc::Result MuxRpc::image_read(const remote_exec::wire::ImageReadRequest& request) const {
    try {
        const std::string workdir = request.workdir.has ? request.workdir.value : std::string();
        const std::string path = resolve_typed_input_path(paths_, workdir, request.path);
        authorize_sandbox_path(paths_, SANDBOX_READ, path);
        const ImageReadResult image = read_image_original(path);

        remote_exec::wire::ImageReadResponse response;
        response.image_url =
            "data:" + image.mime_type + ";base64," + base64_encode_bytes(image.bytes);
        if (request.detail.has) {
            response.detail.has = true;
            response.detail.value = request.detail.value;
        }
        Result result;
        result.ok = true;
        result.body = remote_exec::wire::encode(response);
        return result;
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what());
    } catch (const ImageFailure& failure) {
        return make_error(image_error_code_name(failure.code), failure.what());
    } catch (const std::exception& error) {
        return make_error("internal_error", error.what());
    }
}

MuxRpc::Result MuxRpc::patch_apply(const remote_exec::wire::PatchApplyRequest& request) const {
    if (!allow_apply_patch_) {
        return make_error("patch_disabled", "apply_patch is disabled by daemon config");
    }
    try {
        const std::string workdir = request.workdir.has ? request.workdir.value : std::string();
        const std::string resolved_workdir = resolve_typed_workdir(paths_, workdir);
        const PatchApplyResult applied = apply_patch_with_options(
            resolved_workdir,
            request.patch,
            make_patch_path_authorizer(paths_),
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
        Result result;
        result.ok = true;
        result.body = remote_exec::wire::encode(response);
        return result;
    } catch (const SandboxError& error) {
        return make_error("sandbox_denied", error.what());
    } catch (const std::exception& error) {
        return make_error("patch_failed", error.what());
    }
}
