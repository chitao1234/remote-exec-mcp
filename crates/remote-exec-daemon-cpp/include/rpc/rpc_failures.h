#pragma once

#include <stdexcept>
#include <string>

#include "generated/contract.h"

enum class TransferRpcCode {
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

enum class ImageRpcCode {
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
    TransferFailure(TransferRpcCode code, const std::string& message);

    TransferRpcCode code;
};

class ImageFailure : public std::runtime_error {
public:
    ImageFailure(ImageRpcCode code, const std::string& message);

    ImageRpcCode code;
};

const char* transfer_error_code_name(TransferRpcCode code);
const char* image_error_code_name(ImageRpcCode code);
remote_exec::contract::ErrorKind transfer_error_kind(TransferRpcCode code);
remote_exec::contract::ErrorKind image_error_kind(ImageRpcCode code);

// Catalog entry for a wire code, or the internal entry when the code is not
// catalogued.
const remote_exec::contract::ErrorSpec* rpc_error_spec(const char* wire);
