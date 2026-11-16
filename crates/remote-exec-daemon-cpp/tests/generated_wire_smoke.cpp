#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "generated/contract.h"
#include "generated/wire_codecs.h"
#include "mux/envelope.h"

using remote_exec::contract::MessageKind;
using remote_exec::wire::EntryEnd;
using remote_exec::wire::EntryStart;
using remote_exec::wire::Error;
using remote_exec::wire::ExecOutputChunk;
using remote_exec::wire::ForwardRegister;
using remote_exec::wire::Hello;
using remote_exec::wire::ImportOpen;
using remote_exec::wire::ReplayInfo;
using remote_exec::wire::SourceTerminal;
using remote_exec::wire::TranscriptOpenResult;
using remote_exec::wire::TranscriptSeal;
using remote_exec::wire::TransferAccept;
using remote_exec::wire::Warning;
using remote_exec::wire::Welcome;

namespace {

Json read_json(const std::string& path) {
    std::ifstream input(path.c_str());
    if (!input) {
        std::fprintf(stderr, "cannot open %s\n", path.c_str());
        return Json();
    }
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

bool check_id(const Json& fixture, const char* key, std::size_t expected_bytes) {
    if (!fixture.contains(key) || !fixture[key].is_string()) {
        std::fprintf(stderr, "id fixture is missing %s\n", key);
        return false;
    }
    const std::string value = fixture[key].get<std::string>();
    if (value.size() != expected_bytes * 2U) {
        std::fprintf(stderr, "id fixture %s has the wrong length\n", key);
        return false;
    }
    for (std::size_t index = 0U; index < value.size(); index += 2U) {
        std::uint8_t high = 0U;
        std::uint8_t low = 0U;
        if (!hex_digit(value[index], &high) || !hex_digit(value[index + 1U], &low)) {
            std::fprintf(stderr, "id fixture %s is not lowercase hex\n", key);
            return false;
        }
        const std::uint8_t byte = static_cast<std::uint8_t>((high << 4U) | low);
        if (byte != static_cast<std::uint8_t>((index / 2U) % 256U)) {
            std::fprintf(stderr, "id fixture %s does not match the shared vector\n", key);
            return false;
        }
    }
    return true;
}

bool check_ids(const std::string& path) {
    const Json fixture = read_json(path);
    if (fixture.is_null()) {
        return false;
    }
    const char* sizes[] = {"target_id_bytes", "instance_id_bytes", "object_id_bytes"};
    const std::size_t expected_sizes[] = {
        remote_exec::contract::kTargetIdBytes,
        remote_exec::contract::kInstanceIdBytes,
        remote_exec::contract::kObjectIdBytes,
    };
    for (std::size_t index = 0U; index < 3U; ++index) {
        const Json& value = fixture[sizes[index]];
        if (!value.is_number_unsigned() || value.get<std::size_t>() != expected_sizes[index]) {
            std::fprintf(stderr, "id fixture %s does not match the generated size\n", sizes[index]);
            return false;
        }
    }
    return check_id(fixture, "target_id", remote_exec::contract::kTargetIdBytes)
           && check_id(fixture, "instance_id", remote_exec::contract::kInstanceIdBytes)
           && check_id(fixture, "object_id", remote_exec::contract::kObjectIdBytes);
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

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <fixture-dir>\n", argv[0]);
        return 2;
    }
    const std::string dir = argv[1];
    const std::string wire = dir + "/wire";
    bool ok = true;
    ok = check<Error>(wire + "/error.json") && ok;
    ok = check<Hello>(wire + "/hello.json") && ok;
    ok = check<Welcome>(wire + "/welcome.json") && ok;
    ok = check<remote_exec::wire::Activate>(wire + "/activate.json") && ok;
    ok = check<remote_exec::wire::Activated>(wire + "/activated.json") && ok;
    ok = check<ExecOutputChunk>(wire + "/output_chunk.json") && ok;
    ok = check<SourceTerminal>(wire + "/exec_terminal.json") && ok;
    ok = check<SourceTerminal>(wire + "/exec_terminal_signalled.json") && ok;
    ok = check<SourceTerminal>(wire + "/exec_terminal_failed.json") && ok;
    ok = check<remote_exec::wire::ExecOpen>(wire + "/exec_open_start.json") && ok;
    ok = check<remote_exec::wire::ExecOpen>(wire + "/exec_open_resume.json") && ok;
    ok = check<remote_exec::wire::ExecRelease>(wire + "/exec_release_committed.json") && ok;
    ok = check<remote_exec::wire::ExecRelease>(wire + "/exec_release_abandon.json") && ok;
    ok = check<remote_exec::wire::ExecReadFailure>(wire + "/exec_read_failure.json") && ok;
    ok = check<TranscriptSeal>(wire + "/transcript_seal_lost.json") && ok;
    ok = check<Warning>(wire + "/warning.json") && ok;
    ok = check<Warning>(wire + "/warning_detail.json") && ok;
    ok = check<ForwardRegister>(wire + "/forward_register.json") && ok;
    ok = check<ForwardRegister>(wire + "/forward_register_udp.json") && ok;
    ok = check<TranscriptSeal>(wire + "/transcript_seal.json") && ok;
    ok = check<remote_exec::wire::GapInfo>(wire + "/transcript_gap.json") && ok;
    ok = check<remote_exec::wire::TranscriptAck>(wire + "/transcript_gap_ack.json") && ok;
    ok = check<remote_exec::wire::TranscriptReadResult>(wire + "/transcript_gap_read.json") && ok;
    ok = check<ImportOpen>(wire + "/import_open.json") && ok;
    ok = check<EntryStart>(wire + "/entry_start.json") && ok;
    ok = check<EntryStart>(wire + "/entry_start_symlink.json") && ok;
    ok = check<EntryEnd>(wire + "/entry_end.json") && ok;
    ok = check<TranscriptOpenResult>(wire + "/transcript_open_result.json") && ok;
    ok = check<ReplayInfo>(wire + "/replay_info.json") && ok;
    ok = check<TransferAccept>(wire + "/transfer_accept.json") && ok;
    ok = check_ids(dir + "/contract/ids.json") && ok;
    ok = check_errors(dir + "/contract/errors.json") && ok;
    ok = check_frame_vectors(dir + "/frame/vectors.json") && ok;
    return ok ? 0 : 1;
}
