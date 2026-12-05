#include "rpc/file_request_utils.h"

FileFailure::FileFailure(
    remote_exec::contract::RpcErrorCode code_value,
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
