#pragma once

#include "core/exception_message.h"
#include "core/logging.h"
#include "mux/mux_session_io.h"
#include "rpc/rpc_failure.h"

namespace mux_session_detail {

// Encoding diagnostics may fail after the destination has committed files.
// Never turn an incomplete description into an authoritative empty snapshot.
inline EncodedMessage encode_transfer_error(
    remote_exec::wire::ErrorReply error,
    std::uint16_t minor,
    std::uint32_t stream_id
) {
    using remote_exec::contract::MessageKind;
    try {
        return encode_message<MessageKind::Error>(error, minor);
    } catch (...) {
        REMOTE_EXEC_CPP_LOG(
            LOG_ERROR,
            "transfer",
            LogMessageBuilder("transfer error reply encoding failed")
                .field("stream", stream_id)
                .quoted_field("code", error.code)
                .quoted_field("cause", exception_message(std::current_exception()))
                .str()
        );
    }

    // The typed outcome, including committed roots and warnings, stays intact.
    error.message = "transfer failure diagnostic could not be encoded";
    error.details = remote_exec::id_tlv::Extensions();
    try {
        return encode_message<MessageKind::Error>(error, minor);
    } catch (...) {
        REMOTE_EXEC_CPP_LOG(
            LOG_ERROR,
            "transfer",
            LogMessageBuilder("transfer result snapshot could not be encoded")
                .field("stream", stream_id)
                .quoted_field("code", error.code)
                .quoted_field("cause", exception_message(std::current_exception()))
                .str()
        );
    }

    // If the actual result cannot be represented, the receiver cannot confirm
    // destination changes. Retain the primary classification, never a fabricated
    // Snapshot with its committed roots removed.
    if (error.transfer_result.has)
        error.transfer_result.value.outcome = remote_exec::wire::TransferOutcome::unconfirmed({});
    error.message = "transfer result could not be encoded; destination outcome is unconfirmed";
    error.details.set(
        "reason",
        remote_exec::id_tlv::ExtensionValue::string("transfer_result_encode_failed")
    );
    return encode_message<MessageKind::Error>(error, minor);
}

inline EncodedMessage encode_transfer_error(
    const RpcFailure& failure,
    std::uint16_t minor,
    std::uint32_t stream_id
) {
    return encode_transfer_error(to_wire_error(failure), minor, stream_id);
}

} // namespace mux_session_detail
