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

namespace {

const remote_exec::contract::ErrorSpec* file_spec(FileRpcCode code) {
    const char* variant = "Internal";
    switch (code) {
    case FileRpcCode::InvalidRequest:
        variant = "BadRequest";
        break;
    case FileRpcCode::SandboxDenied:
        variant = "SandboxDenied";
        break;
    case FileRpcCode::Missing:
        variant = "FileMissing";
        break;
    case FileRpcCode::NotFile:
        variant = "FileNotFile";
        break;
    case FileRpcCode::DecodeFailed:
        variant = "FileDecodeFailed";
        break;
    case FileRpcCode::TooLarge:
        variant = "FileTooLarge";
        break;
    case FileRpcCode::OldStringNotFound:
        variant = "FileOldStringNotFound";
        break;
    case FileRpcCode::OldStringAmbiguous:
        variant = "FileOldStringAmbiguous";
        break;
    case FileRpcCode::ReadFailed:
        variant = "FileReadFailed";
        break;
    case FileRpcCode::WriteFailed:
        variant = "FileWriteFailed";
        break;
    case FileRpcCode::Internal:
        variant = "Internal";
        break;
    }
    const remote_exec::contract::ErrorSpec* spec =
        remote_exec::contract::error_spec_by_variant(variant);
    if (spec == nullptr) {
        spec = remote_exec::contract::error_spec_by_variant("Internal");
    }
    return spec;
}

} // namespace

const char* file_error_code_name(FileRpcCode code) {
    return file_spec(code)->wire;
}
