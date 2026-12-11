#include "rpc/rpc_failures.h"

TransferFailure::TransferFailure(
    remote_exec::contract::RpcErrorCode code,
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
    remote_exec::contract::RpcErrorCode code,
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
