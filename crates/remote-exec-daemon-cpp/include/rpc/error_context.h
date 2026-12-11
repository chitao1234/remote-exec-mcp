#pragma once

#include <cerrno>

#include "core/exception_message.h"
#include "core/logging.h"
#include "core/utf8_text.h"
#include "platform/path_encoding.h"
#include "platform/platform.h"
#include "policy/filesystem_sandbox.h"
#include "port_forward/port_forward_error.h"
#include "rpc/file_request_utils.h"
#include "rpc/rpc_failure.h"
#include "rpc/rpc_failures.h"

inline RpcFailure rpc_failure(remote_exec::contract::RpcErrorCode code, const std::string& cause) {
    RpcFailure error(code);
    error.message = utf8_text::diagnostic(cause);
    return error;
}

template <typename Error> inline void attach_error_path(Error& error, const std::string& path) {
    if (!path.empty() && !error.details.get("path"))
        error.details.set(
            "path",
            remote_exec::id_tlv::ExtensionValue::string(utf8_text::diagnostic(path))
        );
}

template <typename Error> inline void attach_errno(Error& error, int code) {
    if (!code)
        return;
    error.system.has = true;
    error.system.value.os_code.has = true;
    error.system.value.os_code.value = code;
    error.system.value.kind = code == ENOENT                    ? "not_found"
                              : code == ENOTDIR                 ? "not_a_directory"
                              : code == EACCES || code == EPERM ? "permission_denied"
                              : code == EINTR                   ? "interrupted"
                              : code == EINVAL                  ? "invalid_input"
                              : code == ENOSPC                  ? "storage_full"
                              : code == EROFS                   ? "read_only_filesystem"
                                                                : "other";
    error.details.set("native_error_domain", remote_exec::id_tlv::ExtensionValue::string("errno"));
}

// Only the boundary which owns the result maps exceptions. Preserve domain
// codes here; formatting an exception must not change its classification.
inline RpcFailure rpc_failure(const std::exception_ptr& failure) {
    try {
        if (failure)
            std::rethrow_exception(failure);
    } catch (const path_encoding::Error& error) {
        auto result = rpc_failure(remote_exec::contract::RpcErrorCode::BadRequest, error.what());
        result.details.set(
            "reason",
            remote_exec::id_tlv::ExtensionValue::string("filename_encoding")
        );
        return result;
    } catch (const FileFailure& error) {
        auto result = rpc_failure(error.code, error.what());
        result.details = error.details;
        attach_error_path(result, error.path);
        attach_errno(result, error.native_code);
        if (!result.details.get("phase")) {
            const char* phase =
                error.code == remote_exec::contract::RpcErrorCode::FileDecodeFailed  ? "decode"
                : error.code == remote_exec::contract::RpcErrorCode::FileReadFailed  ? "read"
                : error.code == remote_exec::contract::RpcErrorCode::FileWriteFailed ? "write"
                                                                                     : nullptr;
            if (phase)
                result.details.set("phase", remote_exec::id_tlv::ExtensionValue::string(phase));
        }
        return result;
    } catch (const ImageFailure& error) {
        auto result = rpc_failure(error.code, error.what());
        result.details = error.details;
        attach_error_path(result, error.path);
        attach_errno(result, error.native_code);
        if (!error.reason.empty())
            result.details.set(
                "reason",
                remote_exec::id_tlv::ExtensionValue::string(utf8_text::diagnostic(error.reason))
            );
        if (error.has_offset)
            result.details.set("offset", remote_exec::id_tlv::ExtensionValue::uint(error.offset));
        if (!result.details.get("phase")) {
            const char* phase =
                error.code == remote_exec::contract::RpcErrorCode::ImageDecodeFailed    ? "decode"
                : error.code == remote_exec::contract::RpcErrorCode::ImageLimitExceeded ? "decode"
                                                                                        : nullptr;
            if (phase)
                result.details.set("phase", remote_exec::id_tlv::ExtensionValue::string(phase));
        }
        return result;
    } catch (const TransferFailure& error) {
        auto result = rpc_failure(error.code, error.what());
        result.details = error.details;
        attach_error_path(result, error.path);
        attach_errno(result, error.native_code);
        if (error.native_code && !result.details.get("native_message"))
            result.details.set(
                "native_message",
                remote_exec::id_tlv::ExtensionValue::string(
                    utf8_text::diagnostic(errno_error::message_from_errno(error.native_code))
                )
            );
        return result;
    } catch (const SandboxError& error) {
        auto result = rpc_failure(remote_exec::contract::RpcErrorCode::SandboxDenied, error.what());
        attach_error_path(result, error.path);
        if (!error.access.empty())
            result.details.set(
                "access",
                remote_exec::id_tlv::ExtensionValue::string(utf8_text::diagnostic(error.access))
            );
        if (!error.rule.empty())
            result.details.set(
                "sandbox_rule",
                remote_exec::id_tlv::ExtensionValue::string(utf8_text::diagnostic(error.rule))
            );
        if (!error.reason.empty())
            result.details.set(
                "reason",
                remote_exec::id_tlv::ExtensionValue::string(utf8_text::diagnostic(error.reason))
            );
        return result;
    } catch (const PortForwardError& error) {
        auto result = rpc_failure(error.code(), error.what());
        result.system = error.system();
        return result;
    } catch (...) {
    }
    return rpc_failure(remote_exec::contract::RpcErrorCode::Internal, exception_message(failure));
}

inline void report_rpc_failure(
    const char* component,
    std::uint32_t stream_id,
    const RpcFailure& error,
    const std::string& resource = {}
) {
    if (remote_exec::contract::error_spec(error.code)->kind
            != remote_exec::contract::ErrorKind::Internal
        || !log_enabled(LOG_ERROR))
        return;
    auto message = LogMessageBuilder("operation failed");
    message.field("stream", stream_id)
        .quoted_field("operation", error.operation.has ? error.operation.value : "request")
        .quoted_field("code", remote_exec::contract::error_code_name(error.code))
        .quoted_field("cause", error.message);
    if (!resource.empty())
        message.quoted_field("resource", resource);
    log_message(LOG_ERROR, component, message.str());
}

inline void report_rpc_failure(
    const char* component,
    std::uint32_t stream_id,
    const remote_exec::wire::ErrorReply& error,
    const std::string& resource = {}
) {
    remote_exec::contract::ErrorKind kind;
    if (!remote_exec::contract::error_kind_from_name(error.kind.c_str(), &kind)
        || kind != remote_exec::contract::ErrorKind::Internal || !log_enabled(LOG_ERROR))
        return;
    auto message = LogMessageBuilder("operation failed");
    message.field("stream", stream_id)
        .quoted_field("operation", error.operation.has ? error.operation.value : "request")
        .quoted_field("code", error.code)
        .quoted_field("cause", error.message);
    if (!resource.empty())
        message.quoted_field("resource", resource);
    log_message(LOG_ERROR, component, message.str());
}
