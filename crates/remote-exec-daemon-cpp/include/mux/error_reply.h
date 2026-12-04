#pragma once

#include "core/exception_message.h"
#include "core/logging.h"
#include "core/utf8_text.h"
#include "mux/mux_session_io.h"
#include "rpc/rpc_failure.h"

namespace mux_session_detail {

// Only used after an encoding failure. Preserve native diagnostic bytes as
// escaped text, and leave room for structured context and a transfer outcome.
inline void repair_error_text(std::string& text) {
    const std::size_t limit = 4096U;
    const bool truncated = text.size() > limit;
    auto prefix = text.substr(0U, limit);
    // Do not split a valid UTF-8 sequence at the truncation boundary.
    if (truncated)
        while (!prefix.empty()
               && utf8_text::is_continuation_byte(static_cast<unsigned char>(text[prefix.size()])))
            prefix.pop_back();
    text = utf8_text::diagnostic(prefix);
    if (truncated)
        text += " [truncated after error reply encoding failed]";
}

// The normal path encodes the original error without copying or removing any
// context. All top-level Error replies share this fallback, including transfer:
// an incomplete destination snapshot must never become an empty authoritative one.
inline EncodedMessage encode_error_response(
    const remote_exec::wire::ErrorReply& original,
    std::uint16_t minor,
    std::uint32_t stream_id
) {
    using namespace remote_exec;
    try {
        return encode_message<contract::MessageKind::Error>(original, minor);
    } catch (const std::logic_error&) {
        REMOTE_EXEC_CPP_LOG(
            LOG_ERROR,
            "mux",
            LogMessageBuilder("error reply encoding failed")
                .field("stream_id", stream_id)
                .quoted_field("code", original.code)
                .quoted_field("operation", original.operation.value)
                .quoted_field(
                    "diagnostic",
                    utf8_text::diagnostic(preview_text(original.message, LOG_PREVIEW_LIMIT))
                )
                .field("diagnostic_bytes", original.message.size())
                .quoted_field("cause", exception_message(std::current_exception()))
                .str()
        );
    }

    auto error = original;
    for (auto* text :
         {&error.kind,
          &error.code,
          &error.message,
          &error.target.value,
          &error.instance_id.value,
          &error.operation.value,
          &error.request_id.value,
          &error.system.value.kind,
          &error.system.value.endpoint.value,
          &error.quota.value.scope,
          &error.quota.value.resource})
        repair_error_text(*text);
    const auto limit = contract::message_max_envelope_bytes(contract::MessageKind::Error);
    const auto clear_details = [&]() {
        error.details = id_tlv::Extensions();
        error.details.set(
            "reason",
            id_tlv::ExtensionValue::string(
                error.transfer_result.has && error.transfer_result.value.outcome.as_unconfirmed()
                    ? "transfer_result_encode_failed"
                    : "error_reply_encode_failed"
            )
        );
    };
    const auto unconfirm_transfer = [&]() {
        error.transfer_result.value.outcome = wire::TransferOutcome::unconfirmed({});
        error.details.set(
            "reason",
            id_tlv::ExtensionValue::string("transfer_result_encode_failed")
        );
        REMOTE_EXEC_CPP_LOG(
            LOG_ERROR,
            "mux",
            LogMessageBuilder("transfer result could not be encoded; outcome is unconfirmed")
                .field("stream_id", stream_id)
                .quoted_field("code", error.code)
                .str()
        );
    };
    if (error.transfer_result.has
        && !id_tlv::Codec<wire::TransferResult>::check(error.transfer_result.value, minor, nullptr))
        unconfirm_transfer();
    if (id_tlv::Codec<wire::ErrorReply>::size(error, minor) >= limit)
        clear_details();
    if (error.transfer_result.has && id_tlv::Codec<wire::ErrorReply>::size(error, minor) >= limit)
        unconfirm_transfer();
    return encode_message<contract::MessageKind::Error>(error, minor);
}

inline EncodedMessage encode_error_response(
    const RpcFailure& failure,
    std::uint16_t minor,
    std::uint32_t stream_id
) {
    return encode_error_response(to_wire_error(failure), minor, stream_id);
}

} // namespace mux_session_detail
