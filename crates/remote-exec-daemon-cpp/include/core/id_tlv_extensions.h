#pragma once

#include <algorithm>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/id_tlv_value.h"

namespace remote_exec {
namespace id_tlv {

enum class ExtensionKind : std::uint8_t {
    Null = 0,
    Bool = 1,
    UInt = 2,
    SInt = 3,
    Float64 = 4,
    String = 5,
    Bytes = 6,
    Array = 7,
    Map = 8
};

namespace extension_detail {
constexpr std::size_t kMaxDepth = 64U;
inline bool less_bytes(View left, View right) {
    const auto size = std::min(left.size, right.size);
    for (std::size_t index = 0U; index < size; ++index) {
        if (left.data[index] != right.data[index])
            return left.data[index] < right.data[index];
    }
    return left.size < right.size;
}
struct Cursor {
    explicit Cursor(View input) : bytes(input), offset(0U) {}
    bool length(std::size_t* value, std::string* error) {
        std::uint64_t raw;
        Error framing;
        if (!read_uvarint(bytes.data, bytes.size, &offset, &raw, &framing)
            || raw > std::numeric_limits<std::size_t>::max())
            return invalid(error, "invalid extension length");
        *value = static_cast<std::size_t>(raw);
        return true;
    }
    bool take(std::size_t size, View* value, std::string* error) {
        if (size > bytes.size - offset)
            return invalid(error, "truncated extension payload");
        *value = View{bytes.data == nullptr ? nullptr : bytes.data + offset, size};
        offset += size;
        return true;
    }
    bool count(std::size_t minimum_bytes, std::size_t* value, std::string* error) {
        return length(value, error)
               && (*value <= (bytes.size - offset) / minimum_bytes
                   || invalid(error, "invalid extension count"));
    }
    bool key(View* value, std::string* error) {
        std::size_t size;
        return length(&size, error) && take(size, value, error)
               && (utf8_text::valid(value->data, value->size)
                   || invalid(error, "invalid extension key UTF-8"));
    }
    bool value(std::uint8_t* kind, View* payload, std::string* error) {
        View byte;
        std::size_t size;
        if (!take(1U, &byte, error))
            return false;
        *kind = byte.data[0];
        return length(&size, error) && take(size, payload, error);
    }
    bool end(std::string* error) const {
        return offset == bytes.size || invalid(error, "trailing extension bytes");
    }
    View bytes;
    std::size_t offset;
};
inline void append(std::vector<std::uint8_t>* out, View bytes) {
    if (bytes.size != 0U)
        out->insert(out->end(), bytes.data, bytes.data + bytes.size);
}
inline bool canonical_payload(
    std::uint8_t kind,
    View bytes,
    std::size_t depth,
    std::vector<std::uint8_t>* out,
    std::string* error
) {
    if (bytes.size != 0U && bytes.data == nullptr)
        return invalid(error, "null extension payload");
    if (depth > kMaxDepth)
        return invalid(error, "extension nesting is too deep");
    switch (static_cast<ExtensionKind>(kind)) {
    case ExtensionKind::Null:
        if (bytes.size != 0U)
            return invalid(error, "invalid null extension");
        break;
    case ExtensionKind::Bool: {
        bool value;
        if (!Codec<bool>::read(bytes, &value, 0U, error))
            return false;
        break;
    }
    case ExtensionKind::UInt: {
        std::uint64_t value;
        if (!Codec<std::uint64_t>::read(bytes, &value, 0U, error))
            return false;
        break;
    }
    case ExtensionKind::SInt: {
        std::int64_t value;
        if (!Codec<std::int64_t>::read(bytes, &value, 0U, error))
            return false;
        break;
    }
    case ExtensionKind::Float64: {
        double value;
        if (!Codec<double>::read(bytes, &value, 0U, error))
            return false;
        break;
    }
    case ExtensionKind::String:
        if (!utf8_text::valid(bytes.data, bytes.size))
            return invalid(error, "invalid extension UTF-8");
        break;
    case ExtensionKind::Array: {
        Cursor cursor(bytes);
        std::size_t count;
        if (!cursor.count(2U, &count, error))
            return false;
        write_uvarint(out, count);
        for (std::size_t index = 0U; index < count; ++index) {
            std::uint8_t child_kind;
            View payload;
            if (!cursor.value(&child_kind, &payload, error))
                return false;
            std::vector<std::uint8_t> canonical;
            canonical.reserve(payload.size);
            if (!canonical_payload(child_kind, payload, depth + 1U, &canonical, error))
                return false;
            out->push_back(child_kind);
            write_uvarint(out, canonical.size());
            append(out, View{canonical.data(), canonical.size()});
        }
        return cursor.end(error);
    }
    case ExtensionKind::Map: {
        struct Entry {
            View key;
            std::uint8_t kind;
            View payload;
        };
        Cursor cursor(bytes);
        std::size_t count;
        if (!cursor.count(3U, &count, error))
            return false;
        std::vector<Entry> entries;
        entries.reserve(count);
        for (std::size_t index = 0U; index < count; ++index) {
            Entry entry;
            if (!cursor.key(&entry.key, error) || !cursor.value(&entry.kind, &entry.payload, error))
                return false;
            entries.push_back(entry);
        }
        if (!cursor.end(error))
            return false;
        std::sort(entries.begin(), entries.end(), [](const Entry& left, const Entry& right) {
            return less_bytes(left.key, right.key);
        });
        write_uvarint(out, count);
        for (std::size_t index = 0U; index < count; ++index) {
            const Entry& entry = entries[index];
            if (index != 0U && !less_bytes(entries[index - 1U].key, entry.key))
                return invalid(error, "duplicate extension key");
            std::vector<std::uint8_t> canonical;
            canonical.reserve(entry.payload.size);
            if (!canonical_payload(entry.kind, entry.payload, depth + 1U, &canonical, error))
                return false;
            write_uvarint(out, entry.key.size);
            append(out, entry.key);
            out->push_back(entry.kind);
            write_uvarint(out, canonical.size());
            append(out, View{canonical.data(), canonical.size()});
        }
        return true;
    }
    default:
        break; // Unknown value kinds retain their exact bytes.
    }
    append(out, bytes);
    return true;
}
} // namespace extension_detail

class Extensions;

// No mutable payload access: every public construction validates its raw value.
class ExtensionValue {
public:
    ExtensionValue() : kind_(static_cast<std::uint8_t>(ExtensionKind::Null)) {}
    static bool from_raw(std::uint8_t kind, View bytes, ExtensionValue* out, std::string* error) {
        ExtensionValue value;
        value.kind_ = kind;
        value.payload_.reserve(bytes.size);
        if (!extension_detail::canonical_payload(kind, bytes, 0U, &value.payload_, error))
            return false;
        *out = std::move(value);
        return true;
    }
    static ExtensionValue null() { return ExtensionValue(); }
    static ExtensionValue boolean(bool value) { return scalar(ExtensionKind::Bool, value); }
    static ExtensionValue uint(std::uint64_t value) { return scalar(ExtensionKind::UInt, value); }
    static ExtensionValue sint(std::int64_t value) { return scalar(ExtensionKind::SInt, value); }
    static ExtensionValue float64(double value) { return scalar(ExtensionKind::Float64, value); }
    static ExtensionValue string(const std::string& value) {
        std::string error;
        if (!Codec<std::string>::check(value, 0U, &error))
            throw std::invalid_argument(error);
        return scalar(ExtensionKind::String, value);
    }
    static ExtensionValue bytes(std::vector<std::uint8_t> value) {
        ExtensionValue result;
        result.kind_ = static_cast<std::uint8_t>(ExtensionKind::Bytes);
        result.payload_ = std::move(value);
        return result;
    }
    static ExtensionValue array(const std::vector<ExtensionValue>& values);
    static ExtensionValue map(const Extensions& values);
    std::uint8_t kind() const { return kind_; }
    const std::vector<std::uint8_t>& payload() const { return payload_; }
    template <typename T> bool get(ExtensionKind expected, T* out) const {
        if (kind_ != static_cast<std::uint8_t>(expected))
            return false;
        std::string error;
        return Codec<T>::read(View{payload_.data(), payload_.size()}, out, 0U, &error);
    }
    bool operator==(const ExtensionValue& other) const {
        return kind_ == other.kind_ && payload_ == other.payload_;
    }
    bool operator!=(const ExtensionValue& other) const { return !(*this == other); }

private:
    template <typename T> static ExtensionValue scalar(ExtensionKind kind, const T& value) {
        ExtensionValue result;
        result.kind_ = static_cast<std::uint8_t>(kind);
        result.payload_ = encode(value, 0U);
        return result;
    }
    std::uint8_t kind_;
    std::vector<std::uint8_t> payload_;
};

template <> struct Codec<ExtensionValue> {
    static bool check(const ExtensionValue&, std::uint16_t, std::string*) { return true; }
    static std::size_t size(const ExtensionValue& value, std::uint16_t) {
        return 1U + varint_size(value.payload().size()) + value.payload().size();
    }
    static void write(std::vector<std::uint8_t>* out, const ExtensionValue& value, std::uint16_t) {
        out->push_back(value.kind());
        write_uvarint(out, value.payload().size());
        extension_detail::append(out, View{value.payload().data(), value.payload().size()});
    }
    static bool read(View bytes, ExtensionValue* out, std::uint16_t, std::string* error) {
        extension_detail::Cursor cursor(bytes);
        std::uint8_t kind;
        View payload;
        return cursor.value(&kind, &payload, error) && cursor.end(error)
               && ExtensionValue::from_raw(kind, payload, out, error);
    }
};

struct Utf8KeyLess {
    bool operator()(const std::string& left, const std::string& right) const {
        return extension_detail::less_bytes(
            View{reinterpret_cast<const std::uint8_t*>(left.data()), left.size()},
            View{reinterpret_cast<const std::uint8_t*>(right.data()), right.size()}
        );
    }
};

class Extensions {
public:
    using Entries = std::map<std::string, ExtensionValue, Utf8KeyLess>;
    bool empty() const { return entries_.empty(); }
    std::size_t size() const { return entries_.size(); }
    const ExtensionValue* get(const std::string& key) const {
        const auto found = entries_.find(key);
        return found == entries_.end() ? nullptr : &found->second;
    }
    void set(const std::string& key, const ExtensionValue& value) {
        std::string error;
        if (!Codec<std::string>::check(key, 0U, &error))
            throw std::invalid_argument(error);
        entries_[key] = value;
    }
    bool erase(const std::string& key) { return entries_.erase(key) != 0U; }
    const Entries& entries() const { return entries_; }
    bool operator==(const Extensions& other) const { return entries_ == other.entries_; }
    bool operator!=(const Extensions& other) const { return !(*this == other); }

private:
    Entries entries_;
};

template <> struct Codec<Extensions> {
    static bool check(const Extensions&, std::uint16_t, std::string*) { return true; }
    static std::size_t size(const Extensions& value, std::uint16_t minor) {
        std::size_t length = varint_size(value.size());
        for (const auto& entry : value.entries())
            length += varint_size(entry.first.size()) + entry.first.size()
                      + Codec<ExtensionValue>::size(entry.second, minor);
        return length;
    }
    static void write(
        std::vector<std::uint8_t>* out,
        const Extensions& value,
        std::uint16_t minor
    ) {
        write_uvarint(out, value.size());
        for (const auto& entry : value.entries()) {
            write_uvarint(out, entry.first.size());
            out->insert(out->end(), entry.first.begin(), entry.first.end());
            Codec<ExtensionValue>::write(out, entry.second, minor);
        }
    }
    static bool read(View bytes, Extensions* out, std::uint16_t, std::string* error) {
        extension_detail::Cursor cursor(bytes);
        std::size_t count;
        if (!cursor.count(3U, &count, error))
            return false;
        Extensions result;
        for (std::size_t index = 0U; index < count; ++index) {
            View key, payload;
            std::uint8_t kind;
            if (!cursor.key(&key, error) || !cursor.value(&kind, &payload, error))
                return false;
            std::string name;
            if (key.size != 0U)
                name.assign(reinterpret_cast<const char*>(key.data), key.size);
            if (result.get(name) != nullptr)
                return invalid(error, "duplicate extension key");
            ExtensionValue value;
            if (!ExtensionValue::from_raw(kind, payload, &value, error))
                return false;
            result.set(name, value);
        }
        if (!cursor.end(error))
            return false;
        *out = std::move(result);
        return true;
    }
};

inline ExtensionValue ExtensionValue::array(const std::vector<ExtensionValue>& values) {
    std::vector<std::uint8_t> payload;
    write_uvarint(&payload, values.size());
    for (const auto& value : values)
        Codec<ExtensionValue>::write(&payload, value, 0U);
    ExtensionValue result;
    std::string error;
    if (!from_raw(
            static_cast<std::uint8_t>(ExtensionKind::Array),
            View{payload.data(), payload.size()},
            &result,
            &error
        ))
        throw std::invalid_argument(error);
    return result;
}
inline ExtensionValue ExtensionValue::map(const Extensions& values) {
    const auto payload = encode(values, 0U);
    ExtensionValue result;
    std::string error;
    if (!from_raw(
            static_cast<std::uint8_t>(ExtensionKind::Map),
            View{payload.data(), payload.size()},
            &result,
            &error
        ))
        throw std::invalid_argument(error);
    return result;
}

} // namespace id_tlv
} // namespace remote_exec
