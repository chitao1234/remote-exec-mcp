#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

#include "generated/contract.h"

// Wire error codes for the file tools. Names match remote-exec-proto's
// RpcErrorCode wire values.
enum class FileRpcCode {
    InvalidRequest,
    SandboxDenied,
    Missing,
    NotFile,
    DecodeFailed,
    TooLarge,
    OldStringNotFound,
    OldStringAmbiguous,
    ReadFailed,
    WriteFailed,
    Internal,
};

class FileFailure : public std::runtime_error {
public:
    FileFailure(FileRpcCode code, const std::string& message);

    FileRpcCode code;
};

const char* file_error_code_name(FileRpcCode code);

// Byte limits and line windows arrive as JSON numbers that are parsed as u64.
// Parse them without narrowing to the platform long width.
struct FileReadRequestSpec {
    std::string path;
    bool has_offset;
    std::uint64_t offset;
    std::uint64_t limit;
    std::uint64_t max_bytes;
};

struct FileWriteRequestSpec {
    std::string path;
    std::string content;
    std::uint64_t max_bytes;
};

struct FileEditRequestSpec {
    std::string path;
    std::string old_string;
    std::string new_string;
    bool replace_all;
    std::uint64_t max_bytes;
};
