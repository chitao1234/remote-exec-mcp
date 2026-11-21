#pragma once

#include "core/exception_message.h"
#include "core/logging.h"
#include "generated/wire_types.h"
#include "policy/filesystem_sandbox.h"
#include "port_forward/port_forward_error.h"
#include "rpc/file_request_utils.h"
#include "rpc/rpc_failures.h"

inline remote_exec::wire::Error rpc_failure(const char* code, const std::string& cause) {
    const auto spec = rpc_error_spec(code);
    remote_exec::wire::Error error;
    error.kind = remote_exec::contract::error_kind_name(spec->kind);
    error.code = spec->wire;
    error.retryable = spec->retryable;
    error.message = cause;
    return error;
}

// Only the boundary which owns the result maps exceptions. Preserve domain
// codes here; formatting an exception must not change its classification.
inline remote_exec::wire::Error rpc_failure(const std::exception_ptr& failure) {
    const auto cause = exception_message(failure);
    try {
        if (failure)
            std::rethrow_exception(failure);
    } catch (const FileFailure& error) {
        return rpc_failure(file_error_code_name(error.code), cause);
    } catch (const ImageFailure& error) {
        return rpc_failure(image_error_code_name(error.code), cause);
    } catch (const TransferFailure& error) {
        return rpc_failure(transfer_error_code_name(error.code), cause);
    } catch (const SandboxError&) {
        return rpc_failure("sandbox_denied", cause);
    } catch (const PortForwardError& error) {
        auto result = rpc_failure(error.code().c_str(), cause);
        result.system = error.system();
        return result;
    } catch (...) {
    }
    return rpc_failure("internal_error", cause);
}

inline void report_rpc_failure(
    const char* component,
    std::uint32_t stream_id,
    const remote_exec::wire::Error& error,
    const std::string& resource = {}
) {
    if (error.kind != "internal")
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
