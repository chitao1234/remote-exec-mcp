#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "core/id_tlv.h"
#include "core/utf8_text.h"

namespace remote_exec {
namespace id_tlv {
struct View {
    const std::uint8_t* data;
    std::size_t size;
};
inline bool invalid(std::string* error, const char* message) {
    if (error)
        *error = message;
    return false;
}
inline std::size_t varint_size(std::uint64_t value) {
    std::size_t size = 1U;
    while (value >= 0x80U) {
        ++size;
        value >>= 7U;
    }
    return size;
}
inline bool scalar(View bytes, std::uint64_t* value, std::string* error) {
    std::size_t offset = 0U;
    Error framing;
    if (!read_uvarint(bytes.data, bytes.size, &offset, value, &framing) || offset != bytes.size)
        return invalid(error, "invalid integer payload");
    return true;
}
template <typename T, typename Enable = void> struct Codec;

// The count is not a trusted allocation size. Reserve a small initial backing
// allocation, then grow as elements validate. This does not limit wire counts;
// one element larger than the budget still needs one slot.
template <typename T> inline std::size_t initial_capacity(std::size_t count) {
    const std::size_t slots = (64U * 1024U) / sizeof(T);
    return std::min(count, std::max<std::size_t>(1U, slots));
}

template <typename T>
struct Codec<
    T,
    typename std::enable_if<
        std::is_integral<T>::value && std::is_unsigned<T>::value
        && !std::is_same<T, bool>::value>::type> {
    static bool check(T, std::uint16_t, std::string*) { return true; }
    static std::size_t size(T value, std::uint16_t) { return varint_size(value); }
    static void write(std::vector<std::uint8_t>* out, T value, std::uint16_t) {
        write_uvarint(out, value);
    }
    static bool read(View bytes, T* out, std::uint16_t, std::string* error) {
        std::uint64_t value;
        if (!scalar(bytes, &value, error))
            return false;
        if (value > std::numeric_limits<T>::max())
            return invalid(error, "unsigned integer out of range");
        *out = static_cast<T>(value);
        return true;
    }
};
inline std::uint64_t zigzag(std::int64_t value) {
    return (static_cast<std::uint64_t>(value) << 1U) ^ static_cast<std::uint64_t>(-(value < 0));
}
template <typename T>
struct Codec<
    T,
    typename std::enable_if<std::is_integral<T>::value && std::is_signed<T>::value>::type> {
    static bool check(T, std::uint16_t, std::string*) { return true; }
    static std::size_t size(T value, std::uint16_t) { return varint_size(zigzag(value)); }
    static void write(std::vector<std::uint8_t>* out, T value, std::uint16_t) {
        write_uvarint(out, zigzag(value));
    }
    static bool read(View bytes, T* out, std::uint16_t, std::string* error) {
        std::uint64_t raw;
        if (!scalar(bytes, &raw, error))
            return false;
        const std::int64_t value = (raw & 1U) ? -1 - static_cast<std::int64_t>(raw >> 1U)
                                              : static_cast<std::int64_t>(raw >> 1U);
        if (value < std::numeric_limits<T>::min() || value > std::numeric_limits<T>::max())
            return invalid(error, "signed integer out of range");
        *out = static_cast<T>(value);
        return true;
    }
};
template <> struct Codec<bool> {
    static bool check(bool, std::uint16_t, std::string*) { return true; }
    static std::size_t size(bool, std::uint16_t) { return 1U; }
    static void write(std::vector<std::uint8_t>* out, bool value, std::uint16_t) {
        out->push_back(value ? 1U : 0U);
    }
    static bool read(View bytes, bool* out, std::uint16_t, std::string* error) {
        if (bytes.size != 1U || bytes.data == nullptr || bytes.data[0] > 1U)
            return invalid(error, "invalid bool");
        *out = bytes.data[0] != 0U;
        return true;
    }
};
template <> struct Codec<double> {
    static bool check(double, std::uint16_t, std::string*) { return true; }
    static std::size_t size(double, std::uint16_t) { return 8U; }
    static void write(std::vector<std::uint8_t>* out, double value, std::uint16_t) {
        static_assert(
            sizeof(double) == 8U && std::numeric_limits<double>::is_iec559,
            "IEEE-754 binary64 required"
        );
        std::uint64_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        for (unsigned i = 0U; i < 8U; ++i)
            out->push_back(static_cast<std::uint8_t>(bits >> (i * 8U)));
    }
    static bool read(View bytes, double* out, std::uint16_t, std::string* error) {
        if (bytes.size != 8U)
            return invalid(error, "invalid f64");
        std::uint64_t bits = 0U;
        for (unsigned i = 0U; i < 8U; ++i)
            bits |= static_cast<std::uint64_t>(bytes.data[i]) << (i * 8U);
        std::memcpy(out, &bits, sizeof(bits));
        return true;
    }
};
template <> struct Codec<std::string> {
    static bool check(const std::string& value, std::uint16_t, std::string* error) {
        return utf8_text::valid(reinterpret_cast<const std::uint8_t*>(value.data()), value.size())
               || invalid(error, "invalid UTF-8 string");
    }
    static std::size_t size(const std::string& value, std::uint16_t) { return value.size(); }
    static void write(std::vector<std::uint8_t>* out, const std::string& value, std::uint16_t) {
        out->insert(out->end(), value.begin(), value.end());
    }
    static bool read(View bytes, std::string* out, std::uint16_t, std::string* error) {
        if (!utf8_text::valid(bytes.data, bytes.size))
            return invalid(error, "invalid UTF-8 string");
        if (bytes.size == 0U)
            out->clear();
        else
            out->assign(reinterpret_cast<const char*>(bytes.data), bytes.size);
        return true;
    }
};
template <std::size_t N> struct Codec<std::array<std::uint8_t, N>> {
    static bool check(const std::array<std::uint8_t, N>&, std::uint16_t, std::string*) {
        return true;
    }
    static std::size_t size(const std::array<std::uint8_t, N>&, std::uint16_t) { return N; }
    static void write(
        std::vector<std::uint8_t>* out,
        const std::array<std::uint8_t, N>& value,
        std::uint16_t
    ) {
        out->insert(out->end(), value.begin(), value.end());
    }
    static bool read(
        View bytes,
        std::array<std::uint8_t, N>* out,
        std::uint16_t,
        std::string* error
    ) {
        if (bytes.size != N)
            return invalid(error, "invalid byte array size");
        std::copy(bytes.data, bytes.data + N, out->begin());
        return true;
    }
};
template <typename T> struct Codec<std::vector<T>> {
    static bool check(const std::vector<T>& values, std::uint16_t minor, std::string* error) {
        for (const auto& value : values)
            if (!Codec<T>::check(value, minor, error))
                return false;
        return true;
    }
    static std::size_t size(const std::vector<T>& values, std::uint16_t minor) {
        std::size_t total = varint_size(values.size());
        for (const auto& value : values) {
            const auto length = Codec<T>::size(value, minor);
            total += varint_size(length) + length;
        }
        return total;
    }
    static void write(
        std::vector<std::uint8_t>* out,
        const std::vector<T>& values,
        std::uint16_t minor
    ) {
        write_uvarint(out, values.size());
        for (const auto& value : values) {
            write_uvarint(out, Codec<T>::size(value, minor));
            Codec<T>::write(out, value, minor);
        }
    }
    static bool read(View bytes, std::vector<T>* out, std::uint16_t minor, std::string* error) {
        std::size_t offset = 0U;
        std::uint64_t count;
        Error framing;
        if (!read_uvarint(bytes.data, bytes.size, &offset, &count, &framing)
            || count > bytes.size - offset)
            return invalid(error, "invalid array count");
        std::vector<T> values;
        values.reserve(initial_capacity<T>(static_cast<std::size_t>(count)));
        for (std::uint64_t i = 0U; i < count; ++i) {
            std::uint64_t length;
            if (!read_uvarint(bytes.data, bytes.size, &offset, &length, &framing)
                || length > bytes.size - offset)
                return invalid(error, "invalid array length");
            T value;
            if (!Codec<T>::read(
                    View{bytes.data + offset, static_cast<std::size_t>(length)},
                    &value,
                    minor,
                    error
                ))
                return false;
            values.push_back(std::move(value));
            offset += static_cast<std::size_t>(length);
        }
        if (offset != bytes.size)
            return invalid(error, "trailing array bytes");
        *out = std::move(values);
        return true;
    }
};
// Binary is distinct from a counted array; schema byte strings use vector<u8>.
template <> struct Codec<std::vector<std::uint8_t>> {
    static bool check(const std::vector<std::uint8_t>&, std::uint16_t, std::string*) {
        return true;
    }
    static std::size_t size(const std::vector<std::uint8_t>& value, std::uint16_t) {
        return value.size();
    }
    static void write(
        std::vector<std::uint8_t>* out,
        const std::vector<std::uint8_t>& value,
        std::uint16_t
    ) {
        out->insert(out->end(), value.begin(), value.end());
    }
    static bool read(View bytes, std::vector<std::uint8_t>* out, std::uint16_t, std::string*) {
        if (bytes.size == 0U)
            out->clear();
        else
            out->assign(bytes.data, bytes.data + bytes.size);
        return true;
    }
};
template <typename T>
inline std::size_t field_size(std::uint32_t id, const T& value, std::uint16_t minor) {
    const auto length = Codec<T>::size(value, minor);
    return varint_size(id) + varint_size(length) + length;
}
template <typename T>
inline void field(
    std::vector<std::uint8_t>* out,
    std::uint32_t id,
    const T& value,
    std::uint16_t minor
) {
    write_uvarint(out, id);
    write_uvarint(out, Codec<T>::size(value, minor));
    Codec<T>::write(out, value, minor);
}
template <typename T> inline std::vector<std::uint8_t> encode(const T& value, std::uint16_t minor) {
    std::string error;
    if (!Codec<T>::check(value, minor, &error))
        throw std::invalid_argument(error);
    std::vector<std::uint8_t> output;
    output.reserve(Codec<T>::size(value, minor));
    Codec<T>::write(&output, value, minor);
    return output;
}
template <typename T>
inline bool decode(
    const std::vector<std::uint8_t>& bytes,
    T* out,
    std::uint16_t minor,
    std::string* error
) {
    T value;
    if (!Codec<T>::read(View{bytes.data(), bytes.size()}, &value, minor, error))
        return false;
    *out = std::move(value);
    return true;
}
} // namespace id_tlv
} // namespace remote_exec
