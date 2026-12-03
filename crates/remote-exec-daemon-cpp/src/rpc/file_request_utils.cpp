#include "rpc/file_request_utils.h"

FileFailure::FileFailure(
    FileRpcCode code_value,
    const std::string& message,
    const std::string& path_value,
    int native_code_value
)
    : std::runtime_error(message), code(code_value), path(path_value),
      native_code(native_code_value) {
}

FileFailure FileFailure::with_fact(const std::string& key, const std::string& value) const {
    FileFailure result(code, what(), path, native_code);
    result.details = details;
    result.details.set(key, remote_exec::id_tlv::ExtensionValue::string(value));
    return result;
}

FileFailure FileFailure::with_fact(const std::string& key, std::uint64_t value) const {
    FileFailure result(code, what(), path, native_code);
    result.details = details;
    result.details.set(key, remote_exec::id_tlv::ExtensionValue::uint(value));
    return result;
}

remote_exec::contract::RpcErrorCode file_error_code(FileRpcCode code) {
    switch (code) {
    case FileRpcCode::InvalidRequest:
        return remote_exec::contract::RpcErrorCode::BadRequest;
    case FileRpcCode::SandboxDenied:
        return remote_exec::contract::RpcErrorCode::SandboxDenied;
    case FileRpcCode::Missing:
        return remote_exec::contract::RpcErrorCode::FileMissing;
    case FileRpcCode::NotFile:
        return remote_exec::contract::RpcErrorCode::FileNotFile;
    case FileRpcCode::DecodeFailed:
        return remote_exec::contract::RpcErrorCode::FileDecodeFailed;
    case FileRpcCode::TooLarge:
        return remote_exec::contract::RpcErrorCode::FileTooLarge;
    case FileRpcCode::OldStringNotFound:
        return remote_exec::contract::RpcErrorCode::FileOldStringNotFound;
    case FileRpcCode::OldStringAmbiguous:
        return remote_exec::contract::RpcErrorCode::FileOldStringAmbiguous;
    case FileRpcCode::ReadFailed:
        return remote_exec::contract::RpcErrorCode::FileReadFailed;
    case FileRpcCode::WriteFailed:
        return remote_exec::contract::RpcErrorCode::FileWriteFailed;
    case FileRpcCode::Internal:
        return remote_exec::contract::RpcErrorCode::Internal;
    }
    return remote_exec::contract::RpcErrorCode::Internal;
}
