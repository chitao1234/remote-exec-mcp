#pragma once

// Temporary legacy/public adapter. The binary codec header never includes Json.
#include <cmath>

#include "core/id_tlv_extensions.h"
#include "core/json_value.h"

namespace remote_exec {
namespace id_tlv {
namespace extension_json {

inline bool from_json_at(
    const Json& value,
    std::size_t depth,
    ExtensionValue* out,
    std::string* error
) {
    if (depth > extension_detail::kMaxDepth)
        return invalid(error, "extension nesting is too deep");
    if (value.is_null())
        *out = ExtensionValue::null();
    else if (value.is_boolean())
        *out = ExtensionValue::boolean(value.get<bool>());
    else if (value.is_number_unsigned())
        *out = ExtensionValue::uint(value.get<std::uint64_t>());
    else if (value.is_number_integer()) {
        const auto number = value.get<std::int64_t>();
        *out = number < 0 ? ExtensionValue::sint(number)
                          : ExtensionValue::uint(static_cast<std::uint64_t>(number));
    } else if (value.is_number_float())
        *out = ExtensionValue::float64(value.get<double>());
    else if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        if (!Codec<std::string>::check(text, 0U, error))
            return false;
        *out = ExtensionValue::string(text);
    } else if (value.is_array()) {
        std::vector<ExtensionValue> elements;
        elements.reserve(value.size());
        for (const auto& element : value) {
            ExtensionValue item;
            if (!from_json_at(element, depth + 1U, &item, error))
                return false;
            elements.push_back(std::move(item));
        }
        *out = ExtensionValue::array(elements);
    } else if (value.is_object()) {
        Extensions map;
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (!Codec<std::string>::check(it.key(), 0U, error))
                return false;
            ExtensionValue item;
            if (!from_json_at(it.value(), depth + 1U, &item, error))
                return false;
            map.set(it.key(), item);
        }
        *out = ExtensionValue::map(map);
    } else
        return invalid(error, "unsupported JSON extension value");
    return true;
}
inline bool from_json(const Json& value, ExtensionValue* out, std::string* error) {
    return from_json_at(value, 0U, out, error);
}
inline bool from_json_object(const Json& value, Extensions* out, std::string* error) {
    if (value.is_null()) {
        *out = Extensions();
        return true;
    }
    if (!value.is_object())
        return invalid(error, "error details must be an object");
    Extensions map;
    for (auto it = value.begin(); it != value.end(); ++it) {
        ExtensionValue item;
        if (!Codec<std::string>::check(it.key(), 0U, error) || !from_json(it.value(), &item, error))
            return false;
        map.set(it.key(), item);
    }
    *out = std::move(map);
    return true;
}
inline ExtensionValue from_json(const Json& value) {
    ExtensionValue result;
    std::string error;
    if (!from_json(value, &result, &error))
        throw std::invalid_argument(error);
    return result;
}
inline Extensions from_json_object(const Json& value) {
    Extensions result;
    std::string error;
    if (!from_json_object(value, &result, &error))
        throw std::invalid_argument(error);
    return result;
}
inline Json to_json(const ExtensionValue& value);
inline Json to_json(const Extensions& values) {
    Json object = Json::object();
    for (const auto& entry : values.entries())
        object[entry.first] = to_json(entry.second);
    return object;
}
inline Json tagged(const ExtensionValue& value) {
    return Json{{"$id_tlv", {{"kind", value.kind()}, {"payload", value.payload()}}}};
}
inline Json to_json(const ExtensionValue& value) {
    const View bytes{value.payload().data(), value.payload().size()};
    std::string error;
    switch (static_cast<ExtensionKind>(value.kind())) {
    case ExtensionKind::Null:
        return Json();
    case ExtensionKind::Bool: {
        bool result;
        if (!value.get(ExtensionKind::Bool, &result))
            throw std::logic_error("invalid stored extension value");
        return result;
    }
    case ExtensionKind::UInt: {
        std::uint64_t result;
        if (!value.get(ExtensionKind::UInt, &result))
            throw std::logic_error("invalid stored extension value");
        return result;
    }
    case ExtensionKind::SInt: {
        std::int64_t result;
        if (!value.get(ExtensionKind::SInt, &result))
            throw std::logic_error("invalid stored extension value");
        return result;
    }
    case ExtensionKind::Float64: {
        double result;
        if (!value.get(ExtensionKind::Float64, &result))
            throw std::logic_error("invalid stored extension value");
        return std::isfinite(result) ? Json(result) : tagged(value);
    }
    case ExtensionKind::String: {
        std::string result;
        if (!value.get(ExtensionKind::String, &result))
            throw std::logic_error("invalid stored extension value");
        return result;
    }
    case ExtensionKind::Array: {
        extension_detail::Cursor cursor(bytes);
        std::size_t count;
        if (!cursor.count(2U, &count, &error))
            throw std::logic_error(error);
        Json array = Json::array();
        for (std::size_t index = 0U; index < count; ++index) {
            std::uint8_t kind;
            View payload;
            if (!cursor.value(&kind, &payload, &error))
                throw std::logic_error(error);
            ExtensionValue item;
            if (!ExtensionValue::from_raw(kind, payload, &item, &error))
                throw std::logic_error(error);
            array.push_back(to_json(item));
        }
        return array;
    }
    case ExtensionKind::Map: {
        Extensions map;
        if (!Codec<Extensions>::read(bytes, &map, 0U, &error))
            throw std::logic_error(error);
        return to_json(map);
    }
    default:
        return tagged(value);
    }
}

} // namespace extension_json
} // namespace id_tlv
} // namespace remote_exec
