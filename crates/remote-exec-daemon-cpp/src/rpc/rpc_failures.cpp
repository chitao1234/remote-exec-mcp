#include "rpc/rpc_failures.h"

TransferFailure::TransferFailure(TransferRpcCode code, const std::string& message)
    : std::runtime_error(message), code(code) {
}

ImageFailure::ImageFailure(ImageRpcCode code, const std::string& message)
    : std::runtime_error(message), code(code) {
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
