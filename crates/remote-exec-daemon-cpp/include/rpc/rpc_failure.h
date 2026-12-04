#pragma once

#include <string>

#include "generated/contract.h"
#include "generated/wire_types.h"

// An in-process failure keeps its contract code typed until the mux boundary.
// The public ErrorReply remains the existing string-coded wire representation.
struct RpcFailure {
    RpcFailure() : code(remote_exec::contract::RpcErrorCode::Internal) {}
    explicit RpcFailure(remote_exec::contract::RpcErrorCode error_code) : code(error_code) {}

    remote_exec::contract::RpcErrorCode code;
    std::string message;
    remote_exec::id_tlv::Extensions details;
    remote_exec::wire::Optional<std::uint32_t> retry_after_ms;
    remote_exec::wire::Optional<std::string> target;
    remote_exec::wire::Optional<std::string> instance_id;
    remote_exec::wire::Optional<std::string> operation;
    remote_exec::wire::Optional<std::string> request_id;
    remote_exec::wire::Optional<remote_exec::wire::SystemContext> system;
    remote_exec::wire::Optional<remote_exec::wire::QuotaContext> quota;
    remote_exec::wire::Optional<remote_exec::wire::TransferResult> transfer_result;
};

inline remote_exec::wire::ErrorReply to_wire_error(const RpcFailure& failure) {
    const auto spec = remote_exec::contract::error_spec(failure.code);
    remote_exec::wire::ErrorReply error;
    error.kind = remote_exec::contract::error_kind_name(spec->kind);
    error.code = spec->wire;
    error.message = failure.message;
    error.details = failure.details;
    error.retryable = spec->retryable;
    error.retry_after_ms = failure.retry_after_ms;
    error.target = failure.target;
    error.instance_id = failure.instance_id;
    error.operation = failure.operation;
    error.request_id = failure.request_id;
    error.system = failure.system;
    error.quota = failure.quota;
    error.transfer_result = failure.transfer_result;
    return error;
}
