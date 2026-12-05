#pragma once

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#include "core/id_tlv_extensions.h"
#include "generated/contract.h"

class FileFailure : public std::runtime_error {
public:
    FileFailure(
        remote_exec::contract::RpcErrorCode code,
        const std::string& message,
        const std::string& path = {},
        int native_code = 0
    );
    FileFailure with_fact(const std::string& key, const std::string& value) const;
    FileFailure with_fact(const std::string& key, std::uint64_t value) const;

    remote_exec::contract::RpcErrorCode code;
    std::string path;
    int native_code;
    remote_exec::id_tlv::Extensions details;
};

// Byte limits and line windows arrive as JSON numbers that are parsed as u64.
// Parse them without narrowing to the platform long width.
struct FileReadRequestSpec {
    std::string path;
    bool has_offset;
    std::uint64_t offset;
    std::uint64_t limit;
    std::uint64_t max_bytes;
    std::string encoding;
};

struct FileWriteRequestSpec {
    std::string path;
    std::string content;
    std::uint64_t max_bytes;
    std::string encoding;
};

// A synchronous operation borrows its immutable request body. Reject temporary
// strings so a spec cannot silently outlive an encoding scratch allocation.
class TextView {
public:
    TextView() : data_(""), size_(0U) {}
    TextView(const char* text) : data_(text), size_(std::strlen(text)) {}
    TextView(const std::string& text) : data_(text.data()), size_(text.size()) {}
    TextView(const char* text, std::size_t size) : data_(text), size_(size) {}
    TextView(std::string&&) = delete;
    const char* data() const { return data_; }
    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0U; }
    char operator[](std::size_t index) const { return data_[index]; }
    std::size_t find(char byte, std::size_t from) const {
        if (from >= size_)
            return std::string::npos;
        const auto found = static_cast<const char*>(std::memchr(data_ + from, byte, size_ - from));
        return found ? static_cast<std::size_t>(found - data_) : std::string::npos;
    }

private:
    const char* data_;
    std::size_t size_;
};

struct FileEditRequestSpec {
    std::string path;
    TextView old_string;
    TextView new_string;
    bool replace_all;
    std::uint64_t max_bytes;
    std::string encoding;
};
