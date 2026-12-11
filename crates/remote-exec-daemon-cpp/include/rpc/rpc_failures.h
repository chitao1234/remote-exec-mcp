#pragma once

#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <string>

#include "core/id_tlv_extensions.h"
#include "generated/contract.h"

inline remote_exec::contract::RpcErrorCode file_io_error_code(
    int native_code,
    remote_exec::contract::RpcErrorCode fallback
) {
    return native_code == EACCES || native_code == EPERM
               ? remote_exec::contract::RpcErrorCode::FilePermissionDenied
               : fallback;
}

class TransferFailure : public std::runtime_error {
public:
    TransferFailure(
        remote_exec::contract::RpcErrorCode code,
        const std::string& message,
        const char* fact_key = nullptr,
        const char* fact_value = nullptr
    );
    TransferFailure with_fact(const std::string& key, const std::string& value) const;
    TransferFailure with_path(const std::string& path) const;
    TransferFailure with_errno(int code) const;

    remote_exec::contract::RpcErrorCode code;
    remote_exec::id_tlv::Extensions details;
    std::string path;
    int native_code = 0;
};

class ImageFailure : public std::runtime_error {
public:
    ImageFailure(
        remote_exec::contract::RpcErrorCode code,
        const std::string& message,
        const std::string& path = {},
        int native_code = 0,
        const std::string& reason = {},
        std::uint64_t offset = 0U,
        bool has_offset = false
    );

    remote_exec::contract::RpcErrorCode code;
    std::string path;
    int native_code;
    std::string reason;
    std::uint64_t offset;
    bool has_offset;
    remote_exec::id_tlv::Extensions details;

    ImageFailure with_fact(const std::string& key, const std::string& value) const;
    ImageFailure with_fact(const std::string& key, std::uint64_t value) const;
};
