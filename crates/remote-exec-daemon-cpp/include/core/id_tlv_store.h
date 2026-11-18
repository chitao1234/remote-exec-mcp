#pragma once

#include <map>

#include "core/id_tlv_value.h"

namespace remote_exec {
namespace id_tlv {
namespace store {

const std::size_t MAX_METADATA_BYTES = 256U * 1024U * 1024U;

// Private stores own their magic and major/minor schema. No wire negotiation or
// durability machinery is attached to this fixed, twelve-byte header.
inline bool decode_file(
    const std::string& bytes,
    const char* magic,
    std::uint16_t major,
    std::uint16_t* minor,
    View* body,
    std::string* error
) {
    if (bytes.size() < 12U || std::memcmp(bytes.data(), magic, 8U) != 0)
        return invalid(
            error,
            "unsupported transcript metadata format; explicit migration required"
        );
    const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
    const auto found = std::uint16_t(data[8]) | (std::uint16_t(data[9]) << 8U);
    if (found != major)
        return invalid(error, "unsupported transcript metadata major; explicit migration required");
    if (bytes.size() > MAX_METADATA_BYTES)
        return invalid(error, "transcript metadata exceeds the file size limit");
    *minor = std::uint16_t(data[10]) | (std::uint16_t(data[11]) << 8U);
    *body = View{data + 12U, bytes.size() - 12U};
    return true;
}

inline std::string encode_file(
    const char* magic,
    std::uint16_t major,
    std::uint16_t minor,
    const std::vector<std::uint8_t>& body
) {
    if (body.size() > MAX_METADATA_BYTES - 12U)
        throw std::runtime_error("transcript metadata exceeds the file size limit");
    std::string out(magic, 8U);
    out.push_back(static_cast<char>(major));
    out.push_back(static_cast<char>(major >> 8U));
    out.push_back(static_cast<char>(minor));
    out.push_back(static_cast<char>(minor >> 8U));
    out.append(body.begin(), body.end());
    return out;
}

// Original payloads belong to their record, preserving unknown minor fields.
// Immutable typed submessages keep their exact bytes through normal rewrites.
class Record {
public:
    bool read(View bytes, std::string* error) {
        std::map<std::uint32_t, std::vector<std::uint8_t>> fields;
        Reader reader(bytes.data, bytes.size);
        Field field;
        for (;;) {
            const auto result = reader.next(&field);
            if (result == Result::End)
                break;
            if (result != Result::Field)
                return invalid(error, "invalid metadata TLV framing");
            if (fields.count(field.id))
                return invalid(error, "duplicate metadata TLV field");
            auto& payload = fields[field.id];
            if (field.length)
                payload.assign(field.payload, field.payload + field.length);
        }
        fields_ = std::move(fields);
        return true;
    }

    bool has(std::uint32_t id) const { return fields_.count(id) != 0U; }

    // Persist all locally known typed fields; wire-minor negotiation does not
    // control this store's independently versioned schema.
    template <typename T> bool get(std::uint32_t id, T* out, std::string* error) const {
        const auto found = fields_.find(id);
        if (found == fields_.end())
            return invalid(error, "missing metadata TLV field");
        return decode(found->second, out, std::numeric_limits<std::uint16_t>::max(), error);
    }

    template <typename T> void set(std::uint32_t id, const T& value) {
        const auto bytes = encode(value, std::numeric_limits<std::uint16_t>::max());
        const auto found = fields_.find(id);
        if (found != fields_.end()) {
            T previous;
            std::string error;
            if (!decode(
                    found->second,
                    &previous,
                    std::numeric_limits<std::uint16_t>::max(),
                    &error
                ))
                throw std::runtime_error(error);
            const auto known = encode(previous, std::numeric_limits<std::uint16_t>::max());
            if (known == bytes)
                return;
            if (known != found->second)
                throw std::runtime_error(
                    "cannot rewrite metadata field containing unsupported information"
                );
        }
        fields_[id] = bytes;
    }

    void set_raw(std::uint32_t id, const std::vector<std::uint8_t>& bytes) { fields_[id] = bytes; }
    void remove(std::uint32_t id) { fields_.erase(id); }

    std::vector<std::uint8_t> bytes() const {
        Writer writer;
        for (const auto& field : fields_)
            if (!writer.field(field.first, field.second.data(), field.second.size()))
                throw std::runtime_error("invalid metadata field");
        return writer.take();
    }

private:
    std::map<std::uint32_t, std::vector<std::uint8_t>> fields_;
};

} // namespace store
} // namespace id_tlv
} // namespace remote_exec
