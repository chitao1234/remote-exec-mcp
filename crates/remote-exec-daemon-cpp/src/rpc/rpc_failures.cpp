#include "rpc/rpc_failures.h"

TransferFailure::TransferFailure(
    TransferRpcCode code,
    const std::string& message,
    const char* fact_key,
    const char* fact_value
)
    : std::runtime_error(message), code(code) {
    if (fact_key && fact_value)
        details.set(fact_key, remote_exec::id_tlv::ExtensionValue::string(fact_value));
}

TransferFailure TransferFailure::with_fact(const std::string& key, const std::string& value) const {
    TransferFailure result(code, what());
    result.details = details;
    result.path = path;
    result.native_code = native_code;
    result.details.set(key, remote_exec::id_tlv::ExtensionValue::string(value));
    return result;
}

TransferFailure TransferFailure::with_path(const std::string& value) const {
    TransferFailure result(code, what());
    result.details = details;
    result.path = value;
    result.native_code = native_code;
    return result;
}

TransferFailure TransferFailure::with_errno(int value) const {
    TransferFailure result(code, what());
    result.details = details;
    result.path = path;
    result.native_code = value;
    return result;
}

ImageFailure::ImageFailure(
    ImageRpcCode code,
    const std::string& message,
    const std::string& path_value,
    int native_code_value,
    const std::string& reason_value,
    std::uint64_t offset_value,
    bool has_offset_value
)
    : std::runtime_error(message), code(code), path(path_value), native_code(native_code_value),
      reason(reason_value), offset(offset_value), has_offset(has_offset_value) {
}

ImageFailure ImageFailure::with_fact(const std::string& key, const std::string& value) const {
    ImageFailure result(code, what(), path, native_code, reason, offset, has_offset);
    result.details = details;
    result.details.set(key, remote_exec::id_tlv::ExtensionValue::string(value));
    return result;
}

ImageFailure ImageFailure::with_fact(const std::string& key, std::uint64_t value) const {
    ImageFailure result(code, what(), path, native_code, reason, offset, has_offset);
    result.details = details;
    result.details.set(key, remote_exec::id_tlv::ExtensionValue::uint(value));
    return result;
}

remote_exec::contract::RpcErrorCode transfer_error_code(TransferRpcCode code) {
    switch (code) {
    case TransferRpcCode::BadRequest:
        return remote_exec::contract::RpcErrorCode::BadRequest;
    case TransferRpcCode::SandboxDenied:
        return remote_exec::contract::RpcErrorCode::SandboxDenied;
    case TransferRpcCode::PathNotAbsolute:
        return remote_exec::contract::RpcErrorCode::TransferPathNotAbsolute;
    case TransferRpcCode::DestinationExists:
        return remote_exec::contract::RpcErrorCode::TransferDestinationExists;
    case TransferRpcCode::ParentMissing:
        return remote_exec::contract::RpcErrorCode::TransferParentMissing;
    case TransferRpcCode::DestinationUnsupported:
        return remote_exec::contract::RpcErrorCode::TransferDestinationUnsupported;
    case TransferRpcCode::CompressionUnsupported:
        return remote_exec::contract::RpcErrorCode::TransferCompressionUnsupported;
    case TransferRpcCode::SourceUnsupported:
        return remote_exec::contract::RpcErrorCode::TransferSourceUnsupported;
    case TransferRpcCode::SourceMissing:
        return remote_exec::contract::RpcErrorCode::TransferSourceMissing;
    case TransferRpcCode::Internal:
        return remote_exec::contract::RpcErrorCode::Internal;
    case TransferRpcCode::TransferFailed:
        return remote_exec::contract::RpcErrorCode::TransferFailed;
    case TransferRpcCode::LimitExceeded:
        return remote_exec::contract::RpcErrorCode::TransferLimitExceeded;
    }
    return remote_exec::contract::RpcErrorCode::Internal;
}

remote_exec::contract::RpcErrorCode image_error_code(ImageRpcCode code) {
    switch (code) {
    case ImageRpcCode::SandboxDenied:
        return remote_exec::contract::RpcErrorCode::SandboxDenied;
    case ImageRpcCode::InvalidDetail:
        return remote_exec::contract::RpcErrorCode::InvalidDetail;
    case ImageRpcCode::Missing:
        return remote_exec::contract::RpcErrorCode::ImageMissing;
    case ImageRpcCode::NotFile:
        return remote_exec::contract::RpcErrorCode::ImageNotFile;
    case ImageRpcCode::DecodeFailed:
        return remote_exec::contract::RpcErrorCode::ImageDecodeFailed;
    case ImageRpcCode::LimitExceeded:
        return remote_exec::contract::RpcErrorCode::ImageLimitExceeded;
    case ImageRpcCode::Internal:
        return remote_exec::contract::RpcErrorCode::Internal;
    }
    return remote_exec::contract::RpcErrorCode::Internal;
}
