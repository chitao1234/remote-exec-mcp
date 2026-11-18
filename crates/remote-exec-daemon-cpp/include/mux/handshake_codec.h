#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "core/id_tlv.h"
#include "core/utf8_text.h"
#include "generated/contract.h"
#include "generated/wire_types.h"

namespace remote_exec {
namespace mux {
namespace handshake_codec {

struct Field {
    bool present;
    const std::uint8_t* data;
    std::size_t size;
};

inline void append_field(
    std::vector<std::uint8_t>* out,
    std::uint32_t id,
    const std::uint8_t* bytes,
    std::size_t size
) {
    id_tlv::write_uvarint(out, id);
    id_tlv::write_uvarint(out, size);
    if (size != 0U)
        out->insert(out->end(), bytes, bytes + size);
}

inline void append_field(
    std::vector<std::uint8_t>* out,
    std::uint32_t id,
    const std::vector<std::uint8_t>& bytes
) {
    append_field(out, id, bytes.data(), bytes.size());
}

inline void append_string(
    std::vector<std::uint8_t>* out,
    std::uint32_t id,
    const std::string& value
) {
    append_field(out, id, reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
}

inline void append_bool(std::vector<std::uint8_t>* out, std::uint32_t id, bool value) {
    const std::uint8_t byte = value ? 1U : 0U;
    append_field(out, id, &byte, 1U);
}

inline void append_uvarint(std::vector<std::uint8_t>* out, std::uint32_t id, std::uint64_t value) {
    std::vector<std::uint8_t> bytes;
    id_tlv::write_uvarint(&bytes, value);
    append_field(out, id, bytes);
}

template <std::size_t N>
inline bool parse_fields(
    const std::uint8_t* bytes,
    std::size_t size,
    std::array<Field, N>* fields
) {
    id_tlv::Reader reader(bytes, size);
    id_tlv::Field item;
    for (;;) {
        const id_tlv::Result result = reader.next(&item);
        if (result == id_tlv::Result::End)
            break;
        if (result == id_tlv::Result::Invalid)
            return false;
        if (item.id < N) {
            Field& field = (*fields)[item.id];
            if (field.present)
                return false;
            field.present = true;
            field.data = item.payload;
            field.size = item.length;
        }
    }
    return true;
}

template <std::size_t N>
inline bool required(const std::array<Field, N>& fields, std::size_t id, const Field** out) {
    if (id >= N || !fields[id].present)
        return false;
    *out = &fields[id];
    return true;
}

inline bool read_uvarint_field(const Field& field, std::uint64_t* value) {
    std::size_t offset = 0U;
    id_tlv::Error error;
    return id_tlv::read_uvarint(field.data, field.size, &offset, value, &error)
           && offset == field.size;
}

inline bool read_u16_field(const Field& field, std::uint16_t* value) {
    std::uint64_t raw = 0U;
    if (!read_uvarint_field(field, &raw)
        || raw > static_cast<std::uint64_t>(std::numeric_limits<std::uint16_t>::max()))
        return false;
    *value = static_cast<std::uint16_t>(raw);
    return true;
}

inline bool read_bool_field(const Field& field, bool* value) {
    if (field.size != 1U || field.data[0] > 1U)
        return false;
    *value = field.data[0] != 0U;
    return true;
}

inline bool read_string_field(const Field& field, std::string* value) {
    if (!utf8_text::valid(field.data, field.size))
        return false;
    if (field.size == 0U)
        value->clear();
    else
        value->assign(reinterpret_cast<const char*>(field.data), field.size);
    return true;
}

inline bool read_yield_time(const Field& field, wire::ExecYieldTime* value) {
    std::array<Field, 4> fields = {};
    const Field* item = nullptr;
    if (!parse_fields(field.data, field.size, &fields) || !required(fields, 1U, &item)
        || !read_uvarint_field(*item, &value->default_ms) || !required(fields, 2U, &item)
        || !read_uvarint_field(*item, &value->min_ms) || !required(fields, 3U, &item)
        || !read_uvarint_field(*item, &value->max_ms))
        return false;
    return true;
}

inline std::vector<std::uint8_t> encode_yield_time(const wire::ExecYieldTime& value) {
    std::vector<std::uint8_t> out;
    append_uvarint(&out, 1U, value.default_ms);
    append_uvarint(&out, 2U, value.min_ms);
    append_uvarint(&out, 3U, value.max_ms);
    return out;
}

inline std::vector<std::uint8_t> encode_metadata(const wire::TargetInfoResponse& value) {
    std::vector<std::uint8_t> policy;
    append_field(&policy, 1U, encode_yield_time(value.exec_yield_policy.exec_command));
    append_field(&policy, 2U, encode_yield_time(value.exec_yield_policy.write_stdin_poll));
    append_field(&policy, 3U, encode_yield_time(value.exec_yield_policy.write_stdin_input));

    std::vector<std::uint8_t> out;
    append_field(&out, 1U, policy);
    append_string(&out, 2U, value.target);
    append_string(&out, 3U, value.daemon_id);
    append_string(&out, 4U, value.daemon_instance_id);
    append_string(&out, 5U, value.identity.daemon_version);
    append_string(&out, 6U, value.identity.hostname);
    append_string(&out, 7U, value.identity.platform);
    append_string(&out, 8U, value.identity.arch);
    append_bool(&out, 9U, value.capabilities.supports_exec);
    append_bool(&out, 10U, value.capabilities.supports_apply_patch);
    append_bool(&out, 11U, value.capabilities.supports_pty);
    append_bool(&out, 12U, value.capabilities.supports_port_forward);
    append_bool(&out, 13U, value.capabilities.supports_file_tools);
    append_bool(&out, 14U, value.supports_image_read);
    append_bool(&out, 15U, value.supports_transcript_sink);
    append_bool(&out, 16U, value.supports_transfer_compression);
    return out;
}

inline bool read_metadata(const Field& field, wire::TargetInfoResponse* value) {
    std::array<Field, 17> fields = {};
    const Field* item = nullptr;
    if (!parse_fields(field.data, field.size, &fields))
        return false;
    if (!required(fields, 1U, &item))
        return false;
    std::array<Field, 4> policy = {};
    if (!parse_fields(item->data, item->size, &policy))
        return false;
    const Field* time = nullptr;
    if (!required(policy, 1U, &time)
        || !read_yield_time(*time, &value->exec_yield_policy.exec_command)
        || !required(policy, 2U, &time)
        || !read_yield_time(*time, &value->exec_yield_policy.write_stdin_poll)
        || !required(policy, 3U, &time)
        || !read_yield_time(*time, &value->exec_yield_policy.write_stdin_input))
        return false;

    if (!required(fields, 2U, &item) || !read_string_field(*item, &value->target)
        || !required(fields, 3U, &item) || !read_string_field(*item, &value->daemon_id)
        || !required(fields, 4U, &item) || !read_string_field(*item, &value->daemon_instance_id)
        || !required(fields, 5U, &item)
        || !read_string_field(*item, &value->identity.daemon_version)
        || !required(fields, 6U, &item) || !read_string_field(*item, &value->identity.hostname)
        || !required(fields, 7U, &item) || !read_string_field(*item, &value->identity.platform)
        || !required(fields, 8U, &item) || !read_string_field(*item, &value->identity.arch)
        || !required(fields, 9U, &item)
        || !read_bool_field(*item, &value->capabilities.supports_exec)
        || !required(fields, 10U, &item)
        || !read_bool_field(*item, &value->capabilities.supports_apply_patch)
        || !required(fields, 11U, &item)
        || !read_bool_field(*item, &value->capabilities.supports_pty)
        || !required(fields, 12U, &item)
        || !read_bool_field(*item, &value->capabilities.supports_port_forward)
        || !required(fields, 13U, &item)
        || !read_bool_field(*item, &value->capabilities.supports_file_tools)
        || !required(fields, 14U, &item) || !read_bool_field(*item, &value->supports_image_read)
        || !required(fields, 15U, &item)
        || !read_bool_field(*item, &value->supports_transcript_sink)
        || !required(fields, 16U, &item)
        || !read_bool_field(*item, &value->supports_transfer_compression))
        return false;
    return true;
}

inline std::vector<std::uint8_t> with_preface(const std::vector<std::uint8_t>& body) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), contract::kProtocolMagic, contract::kProtocolMagic + 8U);
    out.push_back(static_cast<std::uint8_t>(contract::kProtocolMajor & 0xffU));
    out.push_back(static_cast<std::uint8_t>(contract::kProtocolMajor >> 8U));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

inline bool prefaced_body(
    const std::vector<std::uint8_t>& bytes,
    const std::uint8_t** body,
    std::size_t* size
) {
    if (bytes.size() < 10U
        || !std::equal(bytes.begin(), bytes.begin() + 8U, contract::kProtocolMagic))
        return false;
    const std::uint16_t major =
        static_cast<std::uint16_t>(bytes[8]) | static_cast<std::uint16_t>(bytes[9] << 8U);
    if (major != contract::kProtocolMajor)
        return false;
    *body = bytes.data() + 10U;
    *size = bytes.size() - 10U;
    return true;
}

inline std::vector<std::uint8_t> encode_hello(const wire::Hello& value) {
    std::vector<std::uint8_t> body;
    append_uvarint(&body, 1U, value.min_minor);
    append_uvarint(&body, 2U, value.max_minor);
    append_string(&body, 3U, value.broker_id);
    return with_preface(body);
}

inline bool decode_hello(const std::vector<std::uint8_t>& bytes, wire::Hello* value) {
    const std::uint8_t* body = nullptr;
    std::size_t size = 0U;
    std::array<Field, 4> fields = {};
    const Field* item = nullptr;
    if (!prefaced_body(bytes, &body, &size) || !parse_fields(body, size, &fields)
        || !required(fields, 1U, &item) || !read_u16_field(*item, &value->min_minor)
        || !required(fields, 2U, &item) || !read_u16_field(*item, &value->max_minor)
        || !required(fields, 3U, &item) || !read_string_field(*item, &value->broker_id)
        || value->min_minor > value->max_minor)
        return false;
    return true;
}

inline std::vector<std::uint8_t> encode_welcome(const wire::Welcome& value) {
    std::vector<std::uint8_t> body;
    append_uvarint(&body, 1U, value.protocol_minor);
    append_string(&body, 2U, value.daemon_id);
    append_field(&body, 3U, value.instance_id.value.data(), value.instance_id.value.size());
    append_string(&body, 4U, value.connection_id);
    append_field(&body, 5U, encode_metadata(value.metadata));
    return with_preface(body);
}

inline bool decode_welcome(const std::vector<std::uint8_t>& bytes, wire::Welcome* value) {
    const std::uint8_t* body = nullptr;
    std::size_t size = 0U;
    std::array<Field, 6> fields = {};
    const Field* item = nullptr;
    if (!prefaced_body(bytes, &body, &size) || !parse_fields(body, size, &fields)
        || !required(fields, 1U, &item) || !read_u16_field(*item, &value->protocol_minor)
        || value->protocol_minor < contract::kMinProtocolMinor
        || value->protocol_minor > contract::kMaxProtocolMinor || !required(fields, 2U, &item)
        || !read_string_field(*item, &value->daemon_id))
        return false;
    if (!required(fields, 3U, &item) || item->size != value->instance_id.value.size())
        return false;
    std::copy(item->data, item->data + item->size, value->instance_id.value.begin());
    if (!required(fields, 4U, &item) || !read_string_field(*item, &value->connection_id))
        return false;
    if (!required(fields, 5U, &item) || !read_metadata(*item, &value->metadata))
        return false;
    return true;
}

} // namespace handshake_codec
} // namespace mux
} // namespace remote_exec
