#pragma once

// Test fixtures remain readable JSON, but every business frame is sent and
// checked as typed ID-TLV. Invalid fixtures produce a malformed TLV field;
// they never fall back to a default-constructed valid request.
#include "generated/wire_codecs.h"
#include "generated/wire_tlv.h"

namespace test_wire_fixture {
using remote_exec::contract::MessageKind;

template <typename T> std::vector<std::uint8_t> encode_value(const Json& fixture) {
    T value;
    std::string error;
    if (!remote_exec::wire::decode(fixture, &value, &error))
        return std::vector<std::uint8_t>{0U};
    return remote_exec::id_tlv::encode(value, remote_exec::contract::kMaxProtocolMinor);
}
// Public aliases are asserted only in test views; production keeps typed facts.
inline Json project(Json value) {
    if (value.is_array()) {
        for (auto& child : value)
            child = project(std::move(child));
        return value;
    }
    if (!value.is_object())
        return value;
    for (auto& child : value)
        child = project(std::move(child));
    if (!value.contains("code") || !value.contains("message"))
        return value;
    Json& details = value["details"];
    if (!details.is_object())
        details = Json::object();
    if (value.contains("system")) {
        const auto& system = value["system"];
        details["system_error"] = system.at("kind");
        if (system.contains("os_code"))
            details["os_code"] = system["os_code"];
        if (system.contains("endpoint")) {
            details["endpoint"] = system["endpoint"];
            if (system.at("kind") == "address_in_use")
                details["address_in_use"] = system["endpoint"];
        }
    }
    if (value.contains("quota")) {
        const auto& quota = value["quota"];
        details["limit"] = quota.at("scope");
        details["resource"] = quota.at("resource");
        if (quota.contains("same_owner_sessions"))
            details["same_owner_sessions"] = quota["same_owner_sessions"];
    }
    if (value.contains("transfer")) {
        const auto& transfer = value["transfer"];
        const auto& outcome = transfer.at("outcome");
        if (outcome.at("kind") == "snapshot") {
            const auto& partial = outcome.at("value");
            details["partial"] = partial;
            for (const auto& pair : std::vector<std::pair<std::string, std::string>>{
                     {"entries", "entries_copied"},
                     {"files", "files_copied"},
                     {"directories", "directories_copied"},
                     {"bytes", "bytes_copied"},
                     {"destination_state", "destination_state"},
                     {"committed_roots", "committed_paths"}
                 })
                details[pair.second] = partial.at(pair.first);
        } else {
            details["destination_outcome"] = "unconfirmed";
            details["destination_may_have_changed"] = true;
        }
        if (transfer.contains("cleanup_error"))
            details["cleanup_error"] = transfer["cleanup_error"];
    }
    value.erase("system");
    value.erase("quota");
    value.erase("transfer");
    return value;
}

template <typename T> Json json_value(const std::vector<std::uint8_t>& body) {
    T value;
    std::string error;
    if (!remote_exec::id_tlv::decode(
            body,
            &value,
            remote_exec::contract::kMaxProtocolMinor,
            &error
        ))
        throw std::runtime_error("invalid typed test response: " + error);
    return project(remote_exec::wire::encode(value));
}
#define TEST_WIRE_FIXTURE_TYPES(X)                                                                 \
    X(Error, Error)                                                                                \
    X(ExecOutputChunk, ExecOutputChunk)                                                            \
    X(ExecTerminal, SourceTerminal)                                                                \
    X(ExecProgress, ExecProgress)                                                                  \
    X(ReplayInfo, ReplayInfo)                                                                      \
    X(TranscriptOpen, TranscriptOpen)                                                              \
    X(TranscriptOpenResult, TranscriptOpenResult)                                                  \
    X(TranscriptAppendHeader, TranscriptAppendHeader)                                              \
    X(TranscriptAck, TranscriptAck)                                                                \
    X(TranscriptRead, TranscriptRead)                                                              \
    X(TranscriptReadResult, TranscriptReadResult)                                                  \
    X(TranscriptSeal, TranscriptSeal)                                                              \
    X(ForwardRegister, ForwardRegister)                                                            \
    X(ForwardRemove, ForwardRemove)                                                                \
    X(ForwardAccept, ForwardAccept)                                                                \
    X(ForwardDial, ForwardDial)                                                                    \
    X(DatagramHeader, DatagramHeader)                                                              \
    X(ExportOpen, ExportOpen)                                                                      \
    X(Roots, Roots)                                                                                \
    X(ImportOpen, ImportOpen)                                                                      \
    X(TransferAccept, TransferAccept)                                                              \
    X(RootStart, RootStart)                                                                        \
    X(EntryStart, EntryStart)                                                                      \
    X(EntryEnd, EntryEnd)                                                                          \
    X(TransferComplete, TransferComplete)                                                          \
    X(ExecOpen, ExecOpen)                                                                          \
    X(ExecOpened, ExecControlResponse)                                                             \
    X(ExecWriteRequest, ExecWriteRequest)                                                          \
    X(ExecWriteResponse, ExecControlResponse)                                                      \
    X(PatchApplyRequest, PatchApplyRequest)                                                        \
    X(PatchApplyResponse, PatchApplyResponse)                                                      \
    X(ImageReadRequest, ImageReadRequest)                                                          \
    X(ImageReadResponse, ImageReadResponse)                                                        \
    X(FileReadRequest, FileReadRequest)                                                            \
    X(FileReadResponse, FileReadResponse)                                                          \
    X(FileWriteRequest, FileWriteRequest)                                                          \
    X(FileWriteResponse, FileWriteResponse)                                                        \
    X(FileEditRequest, FileEditRequest)                                                            \
    X(FileEditResponse, FileEditResponse)                                                          \
    X(ForwardRegisterAck, ForwardRegisterAck)                                                      \
    X(ForwardRemoveAck, ForwardRemoveAck)                                                          \
    X(ExecTakeover, ExecTakeover)                                                                  \
    X(ExecGap, GapInfo)                                                                            \
    X(ExecStop, ExecStop)                                                                          \
    X(ExecStopped, ExecStopped)                                                                    \
    X(ExecReadFailure, ExecReadFailure)                                                            \
    X(ExecRelease, ExecRelease)                                                                    \
    X(ExecReleased, ExecReleased)                                                                  \
    X(TranscriptSealed, TranscriptSealed)                                                          \
    X(Activate, Activate)                                                                          \
    X(Activated, Activated)

inline std::vector<std::uint8_t> encode(MessageKind kind, const std::string& fixture) {
    if (kind == MessageKind::Hello || kind == MessageKind::Welcome || kind == MessageKind::RawData)
        return std::vector<std::uint8_t>(fixture.begin(), fixture.end());
    const Json value = Json::parse(fixture, nullptr, false);
    if (value.is_discarded())
        return std::vector<std::uint8_t>{0U};
    switch (kind) {
#define TEST_ENCODE(kind, type)                                                                    \
    case MessageKind::kind:                                                                        \
        return encode_value<remote_exec::wire::type>(value);
        TEST_WIRE_FIXTURE_TYPES(TEST_ENCODE)
#undef TEST_ENCODE
    default:
        throw std::logic_error("test fixture has unknown message kind");
    }
}
inline Json json(MessageKind kind, const std::vector<std::uint8_t>& body) {
    switch (kind) {
#define TEST_DECODE(kind, type)                                                                    \
    case MessageKind::kind:                                                                        \
        return json_value<remote_exec::wire::type>(body);
        TEST_WIRE_FIXTURE_TYPES(TEST_DECODE)
#undef TEST_DECODE
    default:
        throw std::logic_error("expected a structured business frame");
    }
}
#undef TEST_WIRE_FIXTURE_TYPES
} // namespace test_wire_fixture
