#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

#include "core/id_tlv_extensions.h"
#include "generated/contract.h"

enum class TransferRpcCode : std::uint8_t {
    BadRequest,
    SandboxDenied,
    PathNotAbsolute,
    DestinationExists,
    ParentMissing,
    DestinationUnsupported,
    CompressionUnsupported,
    SourceUnsupported,
    SourceMissing,
    Internal,
    TransferFailed,
    LimitExceeded,
};

enum class ImageRpcCode : std::uint8_t {
    SandboxDenied,
    InvalidDetail,
    Missing,
    NotFile,
    DecodeFailed,
    LimitExceeded,
    Internal,
};

class TransferFailure : public std::runtime_error {
public:
    TransferFailure(
        TransferRpcCode code,
        const std::string& message,
        const char* fact_key = nullptr,
        const char* fact_value = nullptr
    );
    TransferFailure with_fact(const std::string& key, const std::string& value) const;
    TransferFailure with_path(const std::string& path) const;
    TransferFailure with_errno(int code) const;

    TransferRpcCode code;
    remote_exec::id_tlv::Extensions details;
    std::string path;
    int native_code = 0;
};

class ImageFailure : public std::runtime_error {
public:
    ImageFailure(
        ImageRpcCode code,
        const std::string& message,
        const std::string& path = {},
        int native_code = 0,
        const std::string& reason = {},
        std::uint64_t offset = 0U,
        bool has_offset = false
    );

    ImageRpcCode code;
    std::string path;
    int native_code;
    std::string reason;
    std::uint64_t offset;
    bool has_offset;
    remote_exec::id_tlv::Extensions details;

    ImageFailure with_fact(const std::string& key, const std::string& value) const;
    ImageFailure with_fact(const std::string& key, std::uint64_t value) const;
};

const char* transfer_error_code_name(TransferRpcCode code);
const char* image_error_code_name(ImageRpcCode code);
remote_exec::contract::ErrorKind transfer_error_kind(TransferRpcCode code);
remote_exec::contract::ErrorKind image_error_kind(ImageRpcCode code);

// Catalog entry for a wire code, or the internal entry when the code is not
// catalogued.
const remote_exec::contract::ErrorSpec* rpc_error_spec(const char* wire);
