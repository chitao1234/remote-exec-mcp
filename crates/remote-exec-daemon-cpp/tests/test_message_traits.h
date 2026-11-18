#pragma once

#include <type_traits>

#include "generated/messages.h"
#include "mux/mux_session_io.h"
#include "rpc/mux_rpc.h"

namespace test_message_traits {
using namespace remote_exec::contract;

static_assert(
    std::is_same<
        MessageTraits<MessageKind::ExecOpened>::Payload,
        MessageTraits<MessageKind::ExecWriteResponse>::Payload>::value,
    "different message kinds may share one payload"
);
static_assert(
    std::is_same<
        MessageTraits<MessageKind::ExecTerminal>::Payload,
        remote_exec::wire::SourceTerminal>::value,
    "message names need not equal payload type names"
);
static_assert(
    !MessageTraits<MessageKind::Hello>::kTlv && !MessageTraits<MessageKind::Welcome>::kTlv
        && !MessageTraits<MessageKind::RawData>::kTlv,
    "bootstrap and raw messages cannot use the ordinary typed TLV helper"
);
static_assert(
    MessageTraits<MessageKind::ExecRelease>::kTlv,
    "release has a dedicated stream owner"
);
static_assert(
    std::is_same<RpcTraits<RpcOperation::FileRead>::Request, remote_exec::wire::FileReadRequest>::
            value
        && std::is_same<
            RpcTraits<RpcOperation::FileRead>::Response,
            remote_exec::wire::FileReadResponse>::value,
    "RPC payload types derive from their messages"
);
static_assert(
    RpcTraits<RpcOperation::ExecStop>::kRequestKind == MessageKind::ExecStop
        && RpcTraits<RpcOperation::ExecStop>::ResponseMessage::kKind == MessageKind::ExecStopped,
    "RPC kinds derive from their message descriptors"
);
static_assert(
    !std::is_default_constructible<mux_session_detail::EncodedMessage>::value
        && !std::is_constructible<
            mux_session_detail::EncodedMessage,
            MessageKind,
            std::vector<std::uint8_t>>::value,
    "messages cannot be constructed from an unbound kind and byte buffer"
);
static_assert(
    std::is_same<
        decltype(&mux_session_detail::encode_message<MessageKind::ExecTerminal>),
        mux_session_detail::
            EncodedMessage (*)(const remote_exec::wire::SourceTerminal&, std::uint16_t)>::value,
    "message codec payloads derive from their kind"
);
static_assert(
    std::is_same<
        decltype(&MuxRpc::Result::success<RpcOperation::ImageRead>),
        MuxRpc::Result (*)(const remote_exec::wire::ImageReadResponse&, std::uint16_t)>::value
        && !std::is_default_constructible<MuxRpc::Result>::value,
    "RPC results are constructed only with a bound response or error"
);
} // namespace test_message_traits
