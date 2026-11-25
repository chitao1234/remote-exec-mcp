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

namespace {

const remote_exec::contract::ErrorSpec* spec_for_variant(const char* variant) {
    const remote_exec::contract::ErrorSpec* spec =
        remote_exec::contract::error_spec_by_variant(variant);
    if (spec == nullptr) {
        spec = remote_exec::contract::error_spec_by_variant("Internal");
    }
    return spec;
}

const remote_exec::contract::ErrorSpec* transfer_spec(TransferRpcCode code) {
    const char* variant = "Internal";
    switch (code) {
    case TransferRpcCode::BadRequest:
        variant = "BadRequest";
        break;
    case TransferRpcCode::SandboxDenied:
        variant = "SandboxDenied";
        break;
    case TransferRpcCode::PathNotAbsolute:
        variant = "TransferPathNotAbsolute";
        break;
    case TransferRpcCode::DestinationExists:
        variant = "TransferDestinationExists";
        break;
    case TransferRpcCode::ParentMissing:
        variant = "TransferParentMissing";
        break;
    case TransferRpcCode::DestinationUnsupported:
        variant = "TransferDestinationUnsupported";
        break;
    case TransferRpcCode::CompressionUnsupported:
        variant = "TransferCompressionUnsupported";
        break;
    case TransferRpcCode::SourceUnsupported:
        variant = "TransferSourceUnsupported";
        break;
    case TransferRpcCode::SourceMissing:
        variant = "TransferSourceMissing";
        break;
    case TransferRpcCode::Internal:
        variant = "Internal";
        break;
    case TransferRpcCode::TransferFailed:
        variant = "TransferFailed";
        break;
    case TransferRpcCode::LimitExceeded:
        variant = "TransferLimitExceeded";
        break;
    }
    return spec_for_variant(variant);
}

const remote_exec::contract::ErrorSpec* image_spec(ImageRpcCode code) {
    const char* variant = "Internal";
    switch (code) {
    case ImageRpcCode::SandboxDenied:
        variant = "SandboxDenied";
        break;
    case ImageRpcCode::InvalidDetail:
        variant = "InvalidDetail";
        break;
    case ImageRpcCode::Missing:
        variant = "ImageMissing";
        break;
    case ImageRpcCode::NotFile:
        variant = "ImageNotFile";
        break;
    case ImageRpcCode::DecodeFailed:
        variant = "ImageDecodeFailed";
        break;
    case ImageRpcCode::LimitExceeded:
        variant = "ImageLimitExceeded";
        break;
    case ImageRpcCode::Internal:
        variant = "Internal";
        break;
    }
    return spec_for_variant(variant);
}

} // namespace

const char* transfer_error_code_name(TransferRpcCode code) {
    return transfer_spec(code)->wire;
}

const char* image_error_code_name(ImageRpcCode code) {
    return image_spec(code)->wire;
}

remote_exec::contract::ErrorKind transfer_error_kind(TransferRpcCode code) {
    return transfer_spec(code)->kind;
}

remote_exec::contract::ErrorKind image_error_kind(ImageRpcCode code) {
    return image_spec(code)->kind;
}

const remote_exec::contract::ErrorSpec* rpc_error_spec(const char* wire) {
    const remote_exec::contract::ErrorSpec* spec = remote_exec::contract::error_spec_by_wire(wire);
    if (spec == nullptr) {
        spec = remote_exec::contract::error_spec_by_wire("internal_error");
    }
    return spec;
}
