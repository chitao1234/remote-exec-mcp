#include "test_assert.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "core/id_tlv.h"
#include "generated/contract.h"
#include "generated/minor_fixture_tlv.h"
#include "generated/wire_codecs.h"
#include "mux/envelope.h"
#include "mux/handshake_codec.h"
#include "test_allocation.h"
#include "test_filesystem.h"
#include "test_message_traits.h"
#include "test_wire_fixture.h"

using remote_exec::contract::MessageKind;
using remote_exec::wire::EntryEnd;
using remote_exec::wire::EntryStart;
using remote_exec::wire::Error;
using remote_exec::wire::ExecOutputChunk;
using remote_exec::wire::ForwardRegister;
using remote_exec::wire::Hello;
using remote_exec::wire::ImportOpen;
using remote_exec::wire::InstanceId;
using remote_exec::wire::ReplayInfo;
using remote_exec::wire::SourceTerminal;
using remote_exec::wire::TranscriptOpenResult;
using remote_exec::wire::TranscriptSeal;
using remote_exec::wire::TransferAccept;
using remote_exec::wire::Welcome;

namespace {

bool check_closed_union_moves_large_payloads() {
    using namespace remote_exec;
    wire::ExecStartRequest request;
    request.cmd.assign(1024U * 1024U, 'x');
    const auto pointer = request.cmd.data();
    wire::ExecOpen open;
    {
        allocation_probe::Capture capture(1024U * 1024U);
        open = wire::ExecOpen::start(std::move(request));
        if (!open.as_start() || open.as_start()->cmd.data() != pointer
            || allocation_probe::matching != 0U)
            return false;
    }
    const auto bytes = id_tlv::encode(open, 0U);
    wire::ExecOpen decoded;
    std::string error;
    {
        allocation_probe::Capture capture(1024U * 1024U);
        if (!id_tlv::decode(bytes, &decoded, 0U, &error) || allocation_probe::matching != 1U)
            return false;
    }
    // The decoded command allocation moves through the immutable union. The
    // factory can still copy an lvalue explicitly, preserving normal semantics.
    return decoded.as_start() && decoded.as_start()->cmd == open.as_start()->cmd;
}

Json read_json(const std::string& path) {
    std::istringstream input(test_fs::read_file_bytes(test_fs::bundle_fixture(path)));
    Json parsed = Json::parse(input, nullptr, false);
    if (parsed.is_discarded()) {
        std::fprintf(stderr, "%s is not valid json\n", path.c_str());
        return Json();
    }
    return parsed;
}

bool hex_digit(char value, std::uint8_t* out) {
    if (value >= '0' && value <= '9') {
        *out = static_cast<std::uint8_t>(value - '0');
        return true;
    }
    if (value >= 'a' && value <= 'f') {
        *out = static_cast<std::uint8_t>(value - 'a' + 10);
        return true;
    }
    return false;
}

bool hex_decode(const std::string& text, std::vector<std::uint8_t>* out) {
    if (text.size() % 2U != 0U) {
        return false;
    }
    out->clear();
    out->reserve(text.size() / 2U);
    for (std::size_t index = 0U; index < text.size(); index += 2U) {
        std::uint8_t high = 0U;
        std::uint8_t low = 0U;
        if (!hex_digit(text[index], &high) || !hex_digit(text[index + 1U], &low)) {
            return false;
        }
        out->push_back(static_cast<std::uint8_t>((high << 4U) | low));
    }
    return true;
}

bool check_id_tlv_vectors(const std::string& path) {
    std::istringstream input(test_fs::read_file_bytes(test_fs::bundle_fixture(path)));
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream fields(line);
        std::string name;
        if (!(fields >> name) || name[0] == '#')
            continue;
        std::string hex;
        std::string encoded_text;
        while (fields >> hex) {
            if (hex == "-")
                continue;
            encoded_text += hex;
        }
        std::vector<std::uint8_t> bytes;
        if (!hex_decode(encoded_text, &bytes)) {
            std::fprintf(stderr, "ID-TLV vector %s has invalid hex\n", name.c_str());
            return false;
        }
        remote_exec::id_tlv::Reader reader(bytes.data(), bytes.size());
        remote_exec::id_tlv::Writer writer;
        remote_exec::id_tlv::Field field;
        bool malformed = false;
        for (;;) {
            const auto result = reader.next(&field);
            if (result == remote_exec::id_tlv::Result::End)
                break;
            if (result == remote_exec::id_tlv::Result::Invalid) {
                malformed = true;
                break;
            }
            if (!writer.field(field.id, field.payload, field.length))
                return false;
        }
        const bool expected_invalid = name.compare(0U, 8U, "invalid_") == 0;
        if (malformed != expected_invalid || (!malformed && writer.bytes() != bytes)) {
            std::fprintf(
                stderr,
                "ID-TLV vector %s failed (malformed=%d expected_invalid=%d)\n",
                name.c_str(),
                malformed ? 1 : 0,
                expected_invalid ? 1 : 0
            );
            return false;
        }
    }
    return true;
}

bool check_stdin_start_vectors(const std::string& dir) {
    std::istringstream input(
        test_fs::read_file_bytes(test_fs::bundle_fixture(dir + "/stdin_start_vectors.txt"))
    );
    if (!input)
        return false;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream fields(line);
        std::string name, hex, encoded;
        if (!(fields >> name) || name[0] == '#')
            continue;
        while (fields >> hex)
            encoded += hex;
        std::vector<std::uint8_t> bytes;
        if (!hex_decode(encoded, &bytes))
            return false;
        remote_exec::wire::ExecWriteStart value;
        std::string error;
        const bool valid = remote_exec::id_tlv::decode(
            bytes,
            &value,
            remote_exec::contract::kMaxProtocolMinor,
            &error
        );
        if (valid != (name.compare(0U, 6U, "valid_") == 0))
            return false;
        if (valid && (value.daemon_session_id != "s" || value.content_bytes != 0U))
            return false;
    }
    return true;
}

bool check_handshake_vectors(const std::string& dir) {
    namespace codec = remote_exec::mux::handshake_codec;
    std::istringstream input(
        test_fs::read_file_bytes(test_fs::bundle_fixture(dir + "/handshake_vectors.txt"))
    );
    if (!input)
        return false;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream parts(line);
        std::string name;
        if (!(parts >> name) || name[0] == '#')
            continue;
        std::string hex, bytes_text;
        while (parts >> hex)
            bytes_text += hex;
        std::vector<std::uint8_t> bytes;
        if (!hex_decode(bytes_text, &bytes))
            return false;
        Hello hello;
        std::string error;
        if (name.compare(0U, 8U, "invalid_") == 0) {
            if (codec::decode_hello(bytes, &hello, &error) || error.empty())
                return false;
            if (name == "invalid_previous_major"
                && error
                       != "unsupported protocol major: received "
                              + std::to_string(remote_exec::contract::kProtocolMajor - 1U)
                              + ", expected "
                              + std::to_string(remote_exec::contract::kProtocolMajor))
                return false;
            if (name == "invalid_range"
                && error
                       != "invalid protocol minor range: received 2..=1, expected minimum <= "
                          "maximum")
                return false;
        } else if (name == "welcome") {
            Welcome welcome;
            if (!codec::decode_welcome(bytes, &welcome) || codec::encode_welcome(welcome) != bytes
                || remote_exec::wire::encode(welcome) != read_json(dir + "/wire/welcome.json"))
                return false;
        } else {
            if (!codec::decode_hello(bytes, &hello, &error)
                || remote_exec::wire::encode(hello) != read_json(dir + "/wire/hello.json"))
                return false;
            if (name == "hello" && codec::encode_hello(hello) != bytes)
                return false;
        }
    }
    return true;
}

bool check_hello_bootstrap_range() {
    remote_exec::wire::Hello hello;
    hello.broker_id = "broker-newer";
    hello.min_minor = 2U;
    hello.max_minor = 7U;
    const auto encoded = remote_exec::mux::handshake_codec::encode_hello(hello);
    const auto expected =
        remote_exec::mux::handshake_codec::with_preface(remote_exec::id_tlv::encode(hello, 0U));
    remote_exec::wire::Hello decoded;
    std::string error;
    return encoded == expected
           && remote_exec::mux::handshake_codec::decode_hello(encoded, &decoded, &error)
           && decoded.broker_id == hello.broker_id && decoded.min_minor == 2U
           && decoded.max_minor == 7U;
}

bool check_fixture_dispatch(const std::string& dir) {
    // Every generated kind reaches the fixture adapter. Missing fields may
    // deliberately produce malformed TLV; a missing kind mapping must throw.
    for (unsigned id = 0U; id <= 255U; ++id) {
        MessageKind kind;
        if (!remote_exec::contract::message_kind_from_id(static_cast<std::uint8_t>(id), &kind)
            || kind == MessageKind::RawData)
            continue;
        try {
            test_wire_fixture::encode_typed_body_json(kind, Json::object(), 0U);
        } catch (const std::logic_error&) {
            return false;
        } catch (const std::runtime_error&) {
            // Known messages may require fields; invalid fixtures are rejected.
        }
    }
    for (const auto kind : {MessageKind::Hello, MessageKind::Welcome}) {
        const Json fixture = read_json(
            dir + (kind == MessageKind::Hello ? "/wire/hello.json" : "/wire/welcome.json")
        );
        const auto typed = test_wire_fixture::encode_typed_body_json(kind, fixture, 0U);
        const auto wire = test_wire_fixture::encode_wire_body(kind, fixture.dump());
        const std::uint8_t* body;
        std::size_t size;
        std::string error;
        if (!remote_exec::mux::handshake_codec::prefaced_body(wire, &body, &size, &error)
            || size != typed.size() || !std::equal(typed.begin(), typed.end(), body)
            || test_wire_fixture::decode_typed_body_json(kind, typed, 0U) != fixture
            || test_wire_fixture::json(kind, wire) != fixture)
            return false;
        bool rejected_typed_as_wire = false;
        bool rejected_wire_as_typed = false;
        try {
            test_wire_fixture::json(kind, typed);
        } catch (const std::runtime_error&) {
            rejected_typed_as_wire = true;
        }
        try {
            test_wire_fixture::decode_typed_body_json(kind, wire, 0U);
        } catch (const std::runtime_error&) {
            rejected_wire_as_typed = true;
        }
        if (!rejected_typed_as_wire || !rejected_wire_as_typed)
            return false;
    }
    const Json control = {
        {"daemon_session_id", "source"},
        {"daemon_instance_id", "instance"},
        {"warnings", Json::array()}
    };
    if (test_wire_fixture::encode_typed_body_json(MessageKind::ExecOpened, control, 0U)
        != test_wire_fixture::encode_typed_body_json(MessageKind::ExecWriteResponse, control, 0U))
        return false;
    const std::vector<std::uint8_t> raw = {0U, 255U, '"', '\\', '\n'};
    const std::string raw_fixture(raw.begin(), raw.end());
    if (test_wire_fixture::encode_wire_body(MessageKind::RawData, raw_fixture) != raw)
        return false;
    for (const std::string invalid : {"{}", "null", "not JSON"}) {
        try {
            test_wire_fixture::encode_wire_body(MessageKind::FileReadRequest, invalid);
            return false;
        } catch (const std::runtime_error&) {
        }
    }
    try {
        test_wire_fixture::decode_typed_body_json(MessageKind::RawData, raw, 0U);
        return false;
    } catch (const std::logic_error&) {
        return true;
    }
}

bool check_fixed_error_vectors(const std::string& dir) {
    std::istringstream input(
        test_fs::read_file_bytes(test_fs::bundle_fixture(dir + "/fixed_error_context_vectors.txt"))
    );
    if (!input)
        return false;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream parts(line);
        std::string name, hex, text;
        if (!(parts >> name) || name[0] == '#')
            continue;
        while (parts >> hex)
            text += hex;
        std::vector<std::uint8_t> bytes;
        if (!hex_decode(text, &bytes))
            return false;
        remote_exec::wire::Error value;
        std::string error;
        if (!remote_exec::id_tlv::decode(bytes, &value, 0U, &error)
            || remote_exec::id_tlv::encode(value, 0U) != bytes)
            return false;
        const auto opaque = value.details.get("future");
        if (!opaque || opaque->kind() != 200U
            || opaque->payload() != std::vector<std::uint8_t>{0U, 255U, 17U})
            return false;
        if (value.details.get("partial") || value.details.get("limit"))
            return false;
        if (name == "system") {
            if (!value.system.has || value.system.value.kind != "address_in_use"
                || !value.system.value.os_code.has || value.system.value.os_code.value != 98)
                return false;
        } else if (name == "quota") {
            if (!value.quota.has || value.quota.value.scope != "broker"
                || !value.quota.value.same_owner_sessions.has
                || value.quota.value.same_owner_sessions.value != 3U)
                return false;
        } else if (name == "snapshot") {
            if (!value.transfer.has || !value.transfer.value.outcome.as_snapshot()
                || value.transfer.value.outcome.as_snapshot()->bytes != 3U
                || !value.transfer.value.cleanup_error.has)
                return false;
        } else if (name == "unconfirmed") {
            if (!value.transfer.has || !value.transfer.value.outcome.as_unconfirmed()
                || !value.transfer.value.cleanup_error.has)
                return false;
        } else if (name == "forward") {
            if (value.code != "port_read_failed" || !value.forward_cleanup.has
                || value.forward_cleanup.value.unconfirmed.size() != 1U
                || value.forward_cleanup.value.unconfirmed[0].roles.size() != 2U)
                return false;
        } else
            return false;
    }
    return true;
}

template <typename T> bool check(const std::string& path) {
    const Json expected = read_json(path);
    if (expected.is_null()) {
        return false;
    }
    T decoded{};
    std::string error;
    if (!remote_exec::wire::decode(expected, &decoded, &error)) {
        std::fprintf(stderr, "%s failed to decode: %s\n", path.c_str(), error.c_str());
        return false;
    }
    const Json actual = remote_exec::wire::encode(decoded);
    if (actual != expected) {
        std::fprintf(stderr, "%s did not round-trip\n", path.c_str());
        std::fprintf(stderr, "expected: %s\n", expected.dump().c_str());
        std::fprintf(stderr, "actual:   %s\n", actual.dump().c_str());
        return false;
    }
    return true;
}

template <typename T> bool check_hot_codec(const T&, const std::vector<std::uint8_t>&) {
    return true;
}

bool matches(ByteView view, const std::string& value) {
    return view.size == value.size()
           && (!view.size || std::memcmp(view.data, value.data(), view.size) == 0);
}

bool check_borrowed_request_views() {
    using namespace remote_exec;
    wire::FileEditRequest edit;
    edit.path = "file.txt";
    edit.old_string.assign(128U * 1024U, 'a');
    edit.new_string = "replacement🙂";
    edit.replace_all = true;
    edit.max_bytes = 16U * 1024U * 1024U;
    const auto bytes = id_tlv::encode(edit, 0U);
    id_tlv::FileEditRequestView view;
    std::string error;
    if (!id_tlv::decode_view(ByteView(bytes.data(), bytes.size()), &view, 0U, &error)
        || !matches(view.path, edit.path) || !matches(view.old_string, edit.old_string)
        || !matches(view.new_string, edit.new_string) || !view.replace_all
        || view.max_bytes != edit.max_bytes || view.old_string.data < bytes.data()
        || view.old_string.data + view.old_string.size > bytes.data() + bytes.size())
        return false;
    const auto declared_payload = view.old_string.data;
    if (*declared_payload != 'a')
        return false;

    wire::PatchApplyRequest patch;
    patch.patch = "*** Begin Patch\n*** Add File: file.txt\n+content\n*** End Patch\n";
    patch.workdir.has = true;
    patch.workdir.value = "work";
    const auto patch_bytes = id_tlv::encode(patch, 0U);
    id_tlv::PatchApplyRequestView patch_view;
    if (!id_tlv::decode_view(
            ByteView(patch_bytes.data(), patch_bytes.size()),
            &patch_view,
            0U,
            &error
        )
        || !matches(patch_view.patch, patch.patch) || !patch_view.workdir.has
        || !matches(patch_view.workdir.value, patch.workdir.value)
        || patch_view.patch.data < patch_bytes.data()
        || patch_view.patch.data + patch_view.patch.size > patch_bytes.data() + patch_bytes.size())
        return false;
    // Independent malformed inputs: invalid UTF-8, a repeated known field,
    // and an incomplete field must agree with their owning decoders.
    const std::vector<std::vector<std::uint8_t>> malformed = {
        {1U, 1U, 0xffU},
        {1U, 1U, 'x', 1U, 1U, 'y'},
        {1U, 5U, 'x'},
    };
    for (const auto& invalid : malformed) {
        wire::PatchApplyRequest owned;
        if (id_tlv::decode(invalid, &owned, 0U, &error)
            || id_tlv::decode_view(
                ByteView(invalid.data(), invalid.size()),
                &patch_view,
                0U,
                &error
            ))
            return false;
    }
    return true;
}

bool check_hot_codec(
    const remote_exec::wire::ExecOutputChunk& value,
    const std::vector<std::uint8_t>& bytes
) {
    remote_exec::id_tlv::ExecOutputChunkView view;
    std::string error;
    if (!remote_exec::id_tlv::decode_view(ByteView(bytes.data(), bytes.size()), &view, 0U, &error)
        || view.from_offset != value.from_offset || !matches(view.text, value.text)
        || view.text.data < bytes.data()
        || view.text.data + view.text.size > bytes.data() + bytes.size())
        return false;
    auto owned = value;
    return remote_exec::id_tlv::encode_owned(std::move(owned), 0U).flatten() == bytes;
}

bool check_hot_codec(
    const remote_exec::wire::ImageReadResponse& value,
    const std::vector<std::uint8_t>& bytes
) {
    remote_exec::id_tlv::ImageReadResponseView view;
    std::string error;
    if (!remote_exec::id_tlv::decode_view(ByteView(bytes.data(), bytes.size()), &view, 0U, &error)
        || !matches(view.mime_type, value.mime_type) || view.detail.has != value.detail.has
        || (view.detail.has && !matches(view.detail.value, value.detail.value))
        || view.bytes.size != value.bytes.size()
        || !std::equal(view.bytes.data, view.bytes.data + view.bytes.size, value.bytes.begin())
        || view.bytes.data < bytes.data()
        || view.bytes.data + view.bytes.size > bytes.data() + bytes.size())
        return false;
    auto owned = value;
    return remote_exec::id_tlv::encode_owned(std::move(owned), 0U).flatten() == bytes;
}

template <typename T>
bool check_typed(
    const std::string& dir,
    const std::string& name,
    const std::vector<std::uint8_t>& bytes
) {
    T value;
    std::string error;
    if (!remote_exec::id_tlv::decode(bytes, &value, 0U, &error))
        return false;
    if (remote_exec::id_tlv::encode(value, 0U) != bytes || !check_hot_codec(value, bytes))
        return false;
    T expected;
    if (!remote_exec::wire::decode(read_json(dir + "/wire/" + name + ".json"), &expected, &error))
        return false;
    return remote_exec::wire::encode(value) == remote_exec::wire::encode(expected);
}

bool check_borrowed_vectors(const std::string& dir) {
    using namespace remote_exec;
    std::istringstream input(
        test_fs::read_file_bytes(test_fs::bundle_fixture(dir + "/borrowed_tlv_vectors.txt"))
    );
    if (!input)
        return false;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream parts(line);
        std::string name, word, text;
        if (!(parts >> name) || name[0] == '#')
            continue;
        while (parts >> word)
            text += word;
        std::vector<std::uint8_t> bytes;
        if (!hex_decode(text, &bytes))
            return false;
        const ByteView body(bytes.data(), bytes.size());
        std::string error;
        if (name.compare(0U, 7U, "output_") == 0) {
            wire::ExecOutputChunk owned;
            id_tlv::ExecOutputChunkView view;
            const bool expected = name == "output_unknown" || name == "output_empty";
            if (id_tlv::decode(bytes, &owned, 0U, &error) != expected
                || id_tlv::decode_view(body, &view, 0U, &error) != expected)
                return false;
            if (expected
                && (owned.from_offset != view.from_offset || !matches(view.text, owned.text)))
                return false;
        } else if (name.compare(0U, 6U, "image_") == 0) {
            wire::ImageReadResponse owned;
            id_tlv::ImageReadResponseView view;
            const bool expected = name == "image_optional_empty";
            if (id_tlv::decode(bytes, &owned, 0U, &error) != expected
                || id_tlv::decode_view(body, &view, 0U, &error) != expected)
                return false;
            if (expected && !check_hot_codec(owned, bytes))
                return false;
        } else if (name.compare(0U, 7U, "borrow_") == 0) {
            for (std::uint16_t minor = 0U; minor <= 1U; ++minor) {
                wire::BorrowRecord owned;
                id_tlv::BorrowRecordView view;
                const bool expected = minor == 0U
                                      || (name.compare(0U, 15U, "borrow_invalid_") != 0
                                          && name != "borrow_duplicate_later_text");
                if (id_tlv::decode(bytes, &owned, minor, &error) != expected
                    || id_tlv::decode_view(body, &view, minor, &error) != expected)
                    return false;
                if (expected) {
                    if (!matches(view.text, owned.text) || view.label.has != owned.label.has
                        || (view.label.has && !matches(view.label.value, owned.label.value))
                        || view.enabled != owned.enabled)
                        return false;
                    const auto expected_bytes = id_tlv::encode(owned, minor);
                    if (id_tlv::encode_owned(std::move(owned), minor).flatten() != expected_bytes)
                        return false;
                }
            }
        } else {
            return false;
        }
    }
    wire::ExecOutputChunk output;
    output.text.assign(128U * 1024U, 'x');
    const auto original_text = reinterpret_cast<const std::uint8_t*>(output.text.data());
    auto encoded_output = id_tlv::encode_owned(std::move(output), 0U);
    bool retained_text = false;
    encoded_output.for_each([&](ByteView part) { retained_text |= part.data == original_text; });
    wire::ImageReadResponse image;
    image.mime_type = "image/x";
    image.bytes.assign(128U * 1024U, 255U);
    const auto original_bytes = image.bytes.data();
    auto encoded_image = id_tlv::encode_owned(std::move(image), 0U);
    bool retained_bytes = false;
    encoded_image.for_each([&](ByteView part) { retained_bytes |= part.data == original_bytes; });
    return retained_text && retained_bytes;
}

template <typename T> bool rejects_old_minor_encoding(const T& value) {
    try {
        (void)remote_exec::id_tlv::encode(value, 0U);
        return false;
    } catch (const std::invalid_argument&) {
        return true;
    }
}

bool check_minor_evolution_vectors(const std::string& dir) {
    using namespace remote_exec;
    std::istringstream input(
        test_fs::read_file_bytes(test_fs::bundle_fixture(dir + "/minor_evolution_vectors.txt"))
    );
    if (!input)
        return false;
    std::string line;
    std::vector<std::uint8_t> baseline_bytes;
    std::vector<std::uint8_t> array_baseline_bytes;
    while (std::getline(input, line)) {
        std::istringstream parts(line);
        std::string name;
        if (!(parts >> name) || name[0] == '#')
            continue;
        std::string hex, text;
        while (parts >> hex)
            text += hex;
        std::vector<std::uint8_t> bytes;
        if (!hex_decode(text, &bytes))
            return false;
        std::string error;
        if (name.compare(0U, 6U, "array_") == 0) {
            std::vector<wire::MinorRecord> values;
            if (name == "array_added_mode") {
                if (id_tlv::decode(bytes, &values, 0U, &error)
                    || !id_tlv::decode(bytes, &values, 1U, &error) || values.size() != 1U
                    || values[0].mode != wire::MinorMode::Added
                    || id_tlv::encode(values, 1U) != bytes || !rejects_old_minor_encoding(values))
                    return false;
                continue;
            }
            if (!id_tlv::decode(bytes, &values, 1U, &error) || values.size() != 1U
                || values[0].required != 17U || values[0].mode != wire::MinorMode::Existing
                || values[0].label.has != (name == "array_additions")
                || (values[0].label.has && !values[0].label.value.empty())
                || values[0].enabled != (name == "array_additions")
                || id_tlv::encode(values, 1U) != bytes)
                return false;
            if (name == "array_baseline")
                array_baseline_bytes = bytes;
            else if (name != "array_additions")
                return false;
            if (id_tlv::encode(values, 0U) != array_baseline_bytes
                || !id_tlv::decode(bytes, &values, 0U, &error) || values.size() != 1U
                || values[0].required != 17U || values[0].mode != wire::MinorMode::Existing
                || values[0].label.has || values[0].enabled
                || id_tlv::encode(values, 0U) != array_baseline_bytes)
                return false;
            continue;
        }
        if (name == "enum_added") {
            wire::MinorMode value;
            if (id_tlv::decode(bytes, &value, 0U, &error)
                || !id_tlv::decode(bytes, &value, 1U, &error) || value != wire::MinorMode::Added
                || id_tlv::encode(value, 1U) != bytes || !rejects_old_minor_encoding(value))
                return false;
            continue;
        }
        wire::MinorRecord value;
        if (name == "record_added_mode") {
            if (id_tlv::decode(bytes, &value, 0U, &error)
                || !id_tlv::decode(bytes, &value, 1U, &error)
                || value.mode != wire::MinorMode::Added || id_tlv::encode(value, 1U) != bytes
                || !rejects_old_minor_encoding(value))
                return false;
            continue;
        }
        if (name == "duplicate_label" || name == "duplicate_enabled"
            || name == "invalid_later_bool") {
            if (id_tlv::decode(bytes, &value, 1U, &error))
                return false;
        } else if (name == "unknown_payload") {
            if (!id_tlv::decode(bytes, &value, 1U, &error) || value.required != 17U
                || value.mode != wire::MinorMode::Existing || value.label.has || value.enabled
                || id_tlv::encode(value, 1U) != baseline_bytes)
                return false;
        } else {
            if (!id_tlv::decode(bytes, &value, 1U, &error) || value.required != 17U
                || value.mode != wire::MinorMode::Existing
                || value.label.has != (name != "baseline")
                || (value.label.has && !value.label.value.empty())
                || value.enabled != (name == "additions") || id_tlv::encode(value, 1U) != bytes)
                return false;
            if (name == "baseline")
                baseline_bytes = bytes;
            else if (name != "additions" && name != "optional_empty")
                return false;
            if (id_tlv::encode(value, 0U) != baseline_bytes)
                return false;
        }
        if (!id_tlv::decode(bytes, &value, 0U, &error) || value.required != 17U
            || value.mode != wire::MinorMode::Existing || value.label.has || value.enabled
            || id_tlv::encode(value, 0U) != baseline_bytes)
            return false;
    }
    return !baseline_bytes.empty() && !array_baseline_bytes.empty();
}

bool check_typed_vectors(const std::string& dir) {
    std::istringstream input(
        test_fs::read_file_bytes(test_fs::bundle_fixture(dir + "/typed_tlv_vectors.txt"))
    );
    if (!input)
        return false;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream parts(line);
        std::string name;
        if (!(parts >> name) || name[0] == '#')
            continue;
        std::string hex, text;
        while (parts >> hex)
            text += hex;
        std::vector<std::uint8_t> bytes;
        if (!hex_decode(text, &bytes))
            return false;
#define CHECK_TYPED(type, fixture)                                                                 \
    if (name == fixture) {                                                                         \
        if (!check_typed<remote_exec::wire::type>(dir, name, bytes))                               \
            return false;                                                                          \
        continue;                                                                                  \
    }
        CHECK_TYPED(Hello, "hello")
        CHECK_TYPED(ImageReadResponse, "image_read")
        CHECK_TYPED(Welcome, "welcome")
        CHECK_TYPED(Activate, "activate")
        CHECK_TYPED(Activated, "activated")
        CHECK_TYPED(FileReadComplete, "file_read_complete")
        CHECK_TYPED(FileWriteStart, "file_write_start")
        CHECK_TYPED(ExecWriteStart, "exec_write_start")
        CHECK_TYPED(ExecOutputChunk, "output_chunk")
        CHECK_TYPED(ExecOpen, "exec_open_start")
        CHECK_TYPED(ExecOpen, "exec_open_resume")
        CHECK_TYPED(ExecRelease, "exec_release_committed")
        CHECK_TYPED(ExecRelease, "exec_release_abandon")
        CHECK_TYPED(GapInfo, "transcript_gap")
        CHECK_TYPED(TranscriptAck, "transcript_gap_ack")
        CHECK_TYPED(TranscriptReadResult, "transcript_gap_read")
        CHECK_TYPED(ImportOpen, "import_open")
        CHECK_TYPED(EntryStart, "entry_start")
        CHECK_TYPED(EntryStart, "entry_start_symlink")
        CHECK_TYPED(EntryEnd, "entry_end")
        CHECK_TYPED(ReplayInfo, "replay_info")
        CHECK_TYPED(TransferAccept, "transfer_accept")
#undef CHECK_TYPED
        return false;
    }
    remote_exec::wire::Activate activate;
    remote_exec::wire::ForwardRole role;
    remote_exec::wire::ProcessExit process;
    std::string error;
    if (remote_exec::id_tlv::decode(std::vector<std::uint8_t>{}, &activate, 0U, &error)
        || remote_exec::id_tlv::decode(std::vector<std::uint8_t>{1, 0, 1, 0}, &activate, 0U, &error)
        || remote_exec::id_tlv::decode(std::vector<std::uint8_t>{99}, &role, 0U, &error)
        || remote_exec::id_tlv::decode(
            std::vector<std::uint8_t>{1, 1, 0, 2, 1, 0},
            &process,
            0U,
            &error
        ))
        return false;
    remote_exec::wire::ExecControlResponse control;
    return remote_exec::id_tlv::decode(
               std::vector<std::uint8_t>{1, 1, 'x', 2, 0, 99, 1, 0},
               &control,
               0U,
               &error
           )
           && control.daemon_session_id == "x" && control.warnings.empty()
           && remote_exec::id_tlv::encode(control, 0U)
                  == std::vector<std::uint8_t>{1, 1, 'x', 2, 0};
}

bool check_instance_id_vectors(const std::string& path) {
    const Json cases = read_json(path);
    if (!cases.is_object() || !cases.contains("valid") || !cases["valid"].is_array()
        || !cases.contains("invalid") || !cases["invalid"].is_array()) {
        return false;
    }
    for (const auto& test : cases["valid"]) {
        InstanceId decoded;
        std::string error;
        if (!remote_exec::wire::decode(test.at("wire"), &decoded, &error)
            || remote_exec::wire::encode(decoded) != test.at("wire")) {
            std::fprintf(stderr, "instance id did not round-trip: %s\n", error.c_str());
            return false;
        }
        const auto& bytes = test.at("bytes");
        if (!bytes.is_array() || bytes.size() != decoded.value.size())
            return false;
        for (std::size_t index = 0U; index < decoded.value.size(); ++index)
            if (bytes[index].get<unsigned>() != decoded.value[index])
                return false;
    }
    for (const auto& value : cases["invalid"]) {
        InstanceId decoded;
        std::string error;
        if (remote_exec::wire::decode(value, &decoded, &error)) {
            std::fprintf(stderr, "invalid instance id was accepted: %s\n", value.dump().c_str());
            return false;
        }
    }
    return true;
}

bool check_errors(const std::string& path) {
    const Json fixture = read_json(path);
    if (fixture.is_null() || !fixture.contains("errors") || !fixture["errors"].is_array()) {
        return false;
    }
    const Json& errors = fixture["errors"];
    if (errors.size() != remote_exec::contract::kErrorSpecCount) {
        std::fprintf(stderr, "error fixture count does not match the generated catalogue\n");
        return false;
    }
    bool ok = true;
    for (Json::const_iterator it = errors.begin(); it != errors.end(); ++it) {
        const std::string wire = it->at("wire").get<std::string>();
        const remote_exec::contract::ErrorSpec* spec =
            remote_exec::contract::error_spec_by_wire(wire.c_str());
        if (spec == nullptr) {
            std::fprintf(stderr, "error fixture wire code %s is not generated\n", wire.c_str());
            ok = false;
            continue;
        }
        if (it->at("variant").get<std::string>() != spec->variant
            || std::string(remote_exec::contract::error_kind_name(spec->kind))
                   != it->at("kind").get<std::string>()
            || it->at("retryable").get<bool>() != spec->retryable) {
            std::fprintf(
                stderr,
                "error fixture entry %s does not match the catalogue\n",
                wire.c_str()
            );
            ok = false;
        }
    }
    return ok;
}

bool check_frame_vectors(const std::string& path) {
    const Json fixture = read_json(path);
    if (fixture.is_null() || !fixture.is_array()) {
        return false;
    }
    bool ok = true;
    for (Json::const_iterator it = fixture.begin(); it != fixture.end(); ++it) {
        const std::uint8_t kind_id = it->at("kind").get<std::uint8_t>();
        MessageKind kind = MessageKind::Error;
        if (!remote_exec::contract::message_kind_from_id(kind_id, &kind)) {
            std::fprintf(stderr, "frame vector kind %u is not generated\n", kind_id);
            ok = false;
            continue;
        }
        std::vector<std::uint8_t> body;
        std::vector<std::uint8_t> expected;
        if (!hex_decode(it->at("body_hex").get<std::string>(), &body)
            || !hex_decode(it->at("frame_hex").get<std::string>(), &expected)) {
            std::fprintf(stderr, "frame vector is not valid hex\n");
            ok = false;
            continue;
        }
        const std::vector<std::uint8_t> encoded = remote_exec::mux::encode_envelope(kind, body);
        if (encoded != expected) {
            std::fprintf(stderr, "frame vector kind %u did not encode\n", kind_id);
            ok = false;
            continue;
        }
        MessageKind decoded_kind = MessageKind::Error;
        std::vector<std::uint8_t> decoded_body;
        std::size_t consumed = 0U;
        if (!remote_exec::mux::decode_envelope(expected, &decoded_kind, &decoded_body, &consumed)
            || decoded_kind != kind || decoded_body != body || consumed != expected.size()) {
            std::fprintf(stderr, "frame vector kind %u did not decode\n", kind_id);
            ok = false;
        }
    }
    return ok;
}

bool check_integer_boundaries() {
    remote_exec::wire::TranscriptRead read;
    remote_exec::wire::ExecPtySize size;
    EntryStart entry;
    remote_exec::wire::ProcessExit exit;
    std::string error;
    for (const auto maximum :
         {std::uint64_t(9223372036854775808ULL), std::numeric_limits<std::uint64_t>::max()}) {
        const Json request =
            Json::parse("{\"from_offset\":0,\"max_bytes\":" + std::to_string(maximum) + "}");
        if (!remote_exec::wire::decode(request, &read, &error) || read.max_bytes != maximum) {
            std::fprintf(stderr, "valid u64 boundary rejected: %s\n", error.c_str());
            return false;
        }
    }
    // Both programmatic signed integers and parsed unsigned integers must pass
    // the same range checks, without truncation before validation.
    for (const Json& value : {Json(std::int64_t(65535)), Json(std::uint64_t(65535))}) {
        if (!remote_exec::wire::decode(Json{{"rows", value}, {"cols", 1}}, &size, &error)
            || size.rows != 65535U)
            return false;
    }
    for (const Json& value : {Json(std::int64_t(65536)), Json(std::uint64_t(65536)), Json(-1)}) {
        if (remote_exec::wire::decode(Json{{"rows", value}, {"cols", 1}}, &size, &error)) {
            std::fprintf(stderr, "invalid u16 boundary accepted\n");
            return false;
        }
    }
    Json entry_json{
        {"root_index", std::uint64_t(4294967295ULL)},
        {"rel_path", "file"},
        {"kind", "file"},
        {"size", 0}
    };
    if (!remote_exec::wire::decode(entry_json, &entry, &error)
        || entry.root_index != std::numeric_limits<std::uint32_t>::max())
        return false;
    for (const Json& value :
         {Json(std::int64_t(4294967296LL)), Json(std::uint64_t(4294967296ULL)), Json(-1)}) {
        entry_json["root_index"] = value;
        if (remote_exec::wire::decode(entry_json, &entry, &error)) {
            std::fprintf(stderr, "invalid u32 boundary accepted\n");
            return false;
        }
    }
    for (const Json& value :
         {Json(-1), Json(std::int64_t(-2147483648LL)), Json(std::uint64_t(2147483647ULL))}) {
        if (!remote_exec::wire::decode(Json{{"kind", "code"}, {"value", value}}, &exit, &error))
            return false;
    }
    for (const Json& value :
         {Json(std::uint64_t(2147483648ULL)),
          Json(std::numeric_limits<std::uint64_t>::max()),
          Json(std::int64_t(-2147483649LL))}) {
        if (remote_exec::wire::decode(Json{{"kind", "code"}, {"value", value}}, &exit, &error)) {
            std::fprintf(stderr, "invalid i32 boundary accepted\n");
            return false;
        }
    }
    if (remote_exec::wire::decode(Json{{"from_offset", 0}, {"max_bytes", -1}}, &read, &error)
        || remote_exec::wire::decode(Json{{"from_offset", 0}, {"max_bytes", 1.5}}, &read, &error))
        return false;
    return true;
}

} // namespace

int main(int argc, char** argv) {
    TEST_SUITE("generated-wire-smoke");
    TEST_PHASE("wire fixture checks");
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <fixture-dir>\n", argv[0]);
        return 2;
    }
    const std::string dir = argv[1];
    const std::string wire = dir + "/wire";
    bool ok = true;
    const auto checked = [&](const char* name, bool passed) {
        if (!passed) {
            test_assert::DiagnosticContext context;
            context.field("failed_check", name);
            TEST_RECORD_CONTEXT(context);
        }
        ok = passed && ok;
    };
    checked("check_handshake_vectors(dir)", check_handshake_vectors(dir));
    checked("check_stdin_start_vectors(dir)", check_stdin_start_vectors(dir));
    checked("check_hello_bootstrap_range()", check_hello_bootstrap_range());
    checked("check_fixture_dispatch(dir)", check_fixture_dispatch(dir));
    checked("check_typed_vectors(dir)", check_typed_vectors(dir));
    checked("check_borrowed_vectors(dir)", check_borrowed_vectors(dir));
    checked("check_borrowed_request_views()", check_borrowed_request_views());
    checked("check_minor_evolution_vectors(dir)", check_minor_evolution_vectors(dir));
    checked("check_fixed_error_vectors(dir)", check_fixed_error_vectors(dir));
    checked(
        "check_id_tlv_vectors(dir + \"/id_tlv_vectors.txt\")",
        check_id_tlv_vectors(dir + "/id_tlv_vectors.txt")
    );
    checked("check_integer_boundaries()", check_integer_boundaries());
    checked("check_closed_union_moves_large_payloads()", check_closed_union_moves_large_payloads());
    checked("check<Error>(wire + \"/error.json\")", check<Error>(wire + "/error.json"));
    checked("check<Hello>(wire + \"/hello.json\")", check<Hello>(wire + "/hello.json"));
    checked("check<Welcome>(wire + \"/welcome.json\")", check<Welcome>(wire + "/welcome.json"));
    checked(
        "check<remote_exec::wire::Activate>(wire + \"/activate.json\")",
        check<remote_exec::wire::Activate>(wire + "/activate.json")
    );
    checked(
        "check<remote_exec::wire::Activated>(wire + \"/activated.json\")",
        check<remote_exec::wire::Activated>(wire + "/activated.json")
    );
    checked(
        "check<ExecOutputChunk>(wire + \"/output_chunk.json\")",
        check<ExecOutputChunk>(wire + "/output_chunk.json")
    );
    checked(
        "check<SourceTerminal>(wire + \"/exec_terminal.json\")",
        check<SourceTerminal>(wire + "/exec_terminal.json")
    );
    checked(
        "check<SourceTerminal>(wire + \"/exec_terminal_signalled.json\")",
        check<SourceTerminal>(wire + "/exec_terminal_signalled.json")
    );
    checked(
        "check<SourceTerminal>(wire + \"/exec_terminal_failed.json\")",
        check<SourceTerminal>(wire + "/exec_terminal_failed.json")
    );
    checked(
        "check<remote_exec::wire::ExecOpen>(wire + \"/exec_open_start.json\")",
        check<remote_exec::wire::ExecOpen>(wire + "/exec_open_start.json")
    );
    checked(
        "check<remote_exec::wire::ExecOpen>(wire + \"/exec_open_resume.json\")",
        check<remote_exec::wire::ExecOpen>(wire + "/exec_open_resume.json")
    );
    checked(
        "check<remote_exec::wire::ExecRelease>(wire + \"/exec_release_committed.json\")",
        check<remote_exec::wire::ExecRelease>(wire + "/exec_release_committed.json")
    );
    checked(
        "check<remote_exec::wire::ExecRelease>(wire + \"/exec_release_abandon.json\")",
        check<remote_exec::wire::ExecRelease>(wire + "/exec_release_abandon.json")
    );
    checked(
        "check<remote_exec::wire::ExecReadFailure>(wire + \"/exec_read_failure.json\")",
        check<remote_exec::wire::ExecReadFailure>(wire + "/exec_read_failure.json")
    );
    checked(
        "check<TranscriptSeal>(wire + \"/transcript_seal_lost.json\")",
        check<TranscriptSeal>(wire + "/transcript_seal_lost.json")
    );
    checked(
        "check<ForwardRegister>(wire + \"/forward_register.json\")",
        check<ForwardRegister>(wire + "/forward_register.json")
    );
    checked(
        "check<ForwardRegister>(wire + \"/forward_register_udp.json\")",
        check<ForwardRegister>(wire + "/forward_register_udp.json")
    );
    checked(
        "check<TranscriptSeal>(wire + \"/transcript_seal.json\")",
        check<TranscriptSeal>(wire + "/transcript_seal.json")
    );
    checked(
        "check<remote_exec::wire::GapInfo>(wire + \"/transcript_gap.json\")",
        check<remote_exec::wire::GapInfo>(wire + "/transcript_gap.json")
    );
    checked(
        "check<remote_exec::wire::TranscriptAck>(wire + \"/transcript_gap_ack.json\")",
        check<remote_exec::wire::TranscriptAck>(wire + "/transcript_gap_ack.json")
    );
    checked(
        "check<remote_exec::wire::TranscriptReadResult>(wire + \"/transcript_gap_read.json\")",
        check<remote_exec::wire::TranscriptReadResult>(wire + "/transcript_gap_read.json")
    );
    checked(
        "check<ImportOpen>(wire + \"/import_open.json\")",
        check<ImportOpen>(wire + "/import_open.json")
    );
    checked(
        "check<EntryStart>(wire + \"/entry_start.json\")",
        check<EntryStart>(wire + "/entry_start.json")
    );
    checked(
        "check<EntryStart>(wire + \"/entry_start_symlink.json\")",
        check<EntryStart>(wire + "/entry_start_symlink.json")
    );
    checked(
        "check<EntryEnd>(wire + \"/entry_end.json\")",
        check<EntryEnd>(wire + "/entry_end.json")
    );
    checked(
        "check<TranscriptOpenResult>(wire + \"/transcript_open_result.json\")",
        check<TranscriptOpenResult>(wire + "/transcript_open_result.json")
    );
    checked(
        "check<ReplayInfo>(wire + \"/replay_info.json\")",
        check<ReplayInfo>(wire + "/replay_info.json")
    );
    checked(
        "check<TransferAccept>(wire + \"/transfer_accept.json\")",
        check<TransferAccept>(wire + "/transfer_accept.json")
    );
    checked(
        "check_instance_id_vectors(wire + \"/instance_id_cases.json\")",
        check_instance_id_vectors(wire + "/instance_id_cases.json")
    );
    checked(
        "check_errors(dir + \"/contract/errors.json\")",
        check_errors(dir + "/contract/errors.json")
    );
    checked(
        "check_frame_vectors(dir + \"/frame/vectors.json\")",
        check_frame_vectors(dir + "/frame/vectors.json")
    );
    TEST_ASSERT(ok);
    return ok ? 0 : 1;
}
