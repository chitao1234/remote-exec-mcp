#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace remote_exec {
namespace id_tlv {

enum class Error : std::uint8_t {
    None,
    FieldIdZero,
    FieldIdOutOfRange,
    LengthOutOfRange,
    Truncated,
    NonCanonicalVarint,
    VarintOverflow
};
enum class Result : std::uint8_t { Field, End, Invalid };

struct Field {
    std::uint32_t id;
    const std::uint8_t* payload;
    std::size_t length;
};

inline void write_uvarint(std::vector<std::uint8_t>* output, std::uint64_t value) {
    while (value >= 0x80U) {
        output->push_back(static_cast<std::uint8_t>(value) | 0x80U);
        value >>= 7U;
    }
    output->push_back(static_cast<std::uint8_t>(value));
}

inline bool read_uvarint(
    const std::uint8_t* bytes,
    std::size_t size,
    std::size_t* offset,
    std::uint64_t* value,
    Error* error
) {
    std::uint64_t result = 0U;
    for (unsigned index = 0U; index < 10U; ++index) {
        if (*offset >= size) {
            *error = Error::Truncated;
            return false;
        }
        const std::uint8_t byte = bytes[(*offset)++];
        if (index == 9U && byte > 1U) {
            *error = Error::VarintOverflow;
            return false;
        }
        result |= static_cast<std::uint64_t>(byte & 0x7fU) << (index * 7U);
        if ((byte & 0x80U) == 0U) {
            if (index > 0U && byte == 0U) {
                *error = Error::NonCanonicalVarint;
                return false;
            }
            *value = result;
            *error = Error::None;
            return true;
        }
    }
    *error = Error::VarintOverflow;
    return false;
}

class Writer {
public:
    bool field(std::uint32_t id, const std::uint8_t* payload, std::size_t length) {
        if (id == 0U) {
            error_ = Error::FieldIdZero;
            return false;
        }
        const std::uint64_t wire_length = static_cast<std::uint64_t>(length);
        if (static_cast<std::size_t>(wire_length) != length) {
            error_ = Error::LengthOutOfRange;
            return false;
        }
        if (length != 0U && payload == nullptr) {
            error_ = Error::LengthOutOfRange;
            return false;
        }
        write_uvarint(&bytes_, id);
        write_uvarint(&bytes_, wire_length);
        if (length != 0U) {
            bytes_.insert(bytes_.end(), payload, payload + length);
        }
        error_ = Error::None;
        return true;
    }

    const std::vector<std::uint8_t>& bytes() const { return bytes_; }
    std::vector<std::uint8_t> take() { return std::move(bytes_); }
    Error error() const { return error_; }

private:
    std::vector<std::uint8_t> bytes_;
    Error error_ = Error::None;
};

class Reader {
public:
    Reader(const std::uint8_t* bytes, std::size_t size)
        : bytes_(bytes), size_(size), offset_(0U), error_(Error::None), failed_(false) {}

    Result next(Field* field) {
        if (failed_ || field == nullptr) {
            error_ = Error::LengthOutOfRange;
            return Result::Invalid;
        }
        if (offset_ == size_)
            return Result::End;
        std::uint64_t raw_id = 0U;
        std::uint64_t raw_length = 0U;
        if (!read_uvarint(bytes_, size_, &offset_, &raw_id, &error_))
            return fail();
        if (raw_id == 0U) {
            error_ = Error::FieldIdZero;
            return fail();
        }
        if (raw_id > std::numeric_limits<std::uint32_t>::max()) {
            error_ = Error::FieldIdOutOfRange;
            return fail();
        }
        if (!read_uvarint(bytes_, size_, &offset_, &raw_length, &error_))
            return fail();
        if (raw_length > static_cast<std::uint64_t>(size_ - offset_)) {
            error_ = Error::Truncated;
            return fail();
        }
        field->id = static_cast<std::uint32_t>(raw_id);
        field->length = static_cast<std::size_t>(raw_length);
        field->payload = bytes_ == nullptr ? nullptr : bytes_ + offset_;
        offset_ += field->length;
        error_ = Error::None;
        return Result::Field;
    }

    bool is_empty() const { return offset_ == size_; }
    Error error() const { return error_; }

private:
    Result fail() {
        failed_ = true;
        return Result::Invalid;
    }

    const std::uint8_t* bytes_;
    std::size_t size_;
    std::size_t offset_;
    Error error_;
    bool failed_;
};

} // namespace id_tlv
} // namespace remote_exec
