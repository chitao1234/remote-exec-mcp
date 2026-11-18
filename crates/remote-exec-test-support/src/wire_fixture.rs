//! Explicit fixture adapters. Production wire values never pass through JSON.
use remote_exec_proto::{
    generated::contract::MessageKind,
    id_tlv::value::{self, Value},
};
use serde::{Serialize, de::DeserializeOwned};

fn encode_value<T: Value + DeserializeOwned>(json: serde_json::Value) -> anyhow::Result<Vec<u8>> {
    Ok(value::encode(&serde_json::from_value::<T>(json)?, 0)?)
}
fn decode_value<T: Value + Serialize>(body: &[u8]) -> anyhow::Result<serde_json::Value> {
    Ok(serde_json::to_value(value::decode::<T>(body, 0)?)?)
}
pub fn encode_json(kind: MessageKind, json: serde_json::Value) -> anyhow::Result<Vec<u8>> {
    match kind {
        MessageKind::Hello => encode_value::<remote_exec_proto::wire_contract::Hello>(json),
        MessageKind::Welcome => encode_value::<remote_exec_proto::wire_contract::Welcome>(json),
        MessageKind::Error => encode_value::<remote_exec_proto::wire_contract::Error>(json),
        MessageKind::ExecOutputChunk => {
            encode_value::<remote_exec_proto::wire_contract::ExecOutputChunk>(json)
        }
        MessageKind::ExecTerminal => {
            encode_value::<remote_exec_proto::wire_contract::SourceTerminal>(json)
        }
        MessageKind::ExecProgress => {
            encode_value::<remote_exec_proto::wire_contract::ExecProgress>(json)
        }
        MessageKind::ReplayInfo => {
            encode_value::<remote_exec_proto::wire_contract::ReplayInfo>(json)
        }
        MessageKind::TranscriptOpen => {
            encode_value::<remote_exec_proto::wire_contract::TranscriptOpen>(json)
        }
        MessageKind::TranscriptOpenResult => {
            encode_value::<remote_exec_proto::wire_contract::TranscriptOpenResult>(json)
        }
        MessageKind::TranscriptAppendHeader => {
            encode_value::<remote_exec_proto::wire_contract::TranscriptAppendHeader>(json)
        }
        MessageKind::TranscriptAck => {
            encode_value::<remote_exec_proto::wire_contract::TranscriptAck>(json)
        }
        MessageKind::TranscriptRead => {
            encode_value::<remote_exec_proto::wire_contract::TranscriptRead>(json)
        }
        MessageKind::TranscriptReadResult => {
            encode_value::<remote_exec_proto::wire_contract::TranscriptReadResult>(json)
        }
        MessageKind::TranscriptSeal => {
            encode_value::<remote_exec_proto::wire_contract::TranscriptSeal>(json)
        }
        MessageKind::ForwardRegister => {
            encode_value::<remote_exec_proto::wire_contract::ForwardRegister>(json)
        }
        MessageKind::ForwardRemove => {
            encode_value::<remote_exec_proto::wire_contract::ForwardRemove>(json)
        }
        MessageKind::ForwardAccept => {
            encode_value::<remote_exec_proto::wire_contract::ForwardAccept>(json)
        }
        MessageKind::ForwardDial => {
            encode_value::<remote_exec_proto::wire_contract::ForwardDial>(json)
        }
        MessageKind::DatagramHeader => {
            encode_value::<remote_exec_proto::wire_contract::DatagramHeader>(json)
        }
        MessageKind::ExportOpen => {
            encode_value::<remote_exec_proto::wire_contract::ExportOpen>(json)
        }
        MessageKind::Roots => encode_value::<remote_exec_proto::wire_contract::Roots>(json),
        MessageKind::ImportOpen => {
            encode_value::<remote_exec_proto::wire_contract::ImportOpen>(json)
        }
        MessageKind::TransferAccept => {
            encode_value::<remote_exec_proto::wire_contract::TransferAccept>(json)
        }
        MessageKind::RootStart => encode_value::<remote_exec_proto::wire_contract::RootStart>(json),
        MessageKind::EntryStart => {
            encode_value::<remote_exec_proto::wire_contract::EntryStart>(json)
        }
        MessageKind::EntryEnd => encode_value::<remote_exec_proto::wire_contract::EntryEnd>(json),
        MessageKind::TransferComplete => {
            encode_value::<remote_exec_proto::wire_contract::TransferComplete>(json)
        }
        MessageKind::ExecOpen => encode_value::<remote_exec_proto::wire_contract::ExecOpen>(json),
        MessageKind::ExecOpened => {
            encode_value::<remote_exec_proto::wire_contract::ExecControlResponse>(json)
        }
        MessageKind::ExecWriteRequest => {
            encode_value::<remote_exec_proto::wire_contract::ExecWriteRequest>(json)
        }
        MessageKind::ExecWriteResponse => {
            encode_value::<remote_exec_proto::wire_contract::ExecControlResponse>(json)
        }
        MessageKind::PatchApplyRequest => {
            encode_value::<remote_exec_proto::rpc::PatchApplyRequest>(json)
        }
        MessageKind::PatchApplyResponse => {
            encode_value::<remote_exec_proto::rpc::PatchApplyResponse>(json)
        }
        MessageKind::ImageReadRequest => {
            encode_value::<remote_exec_proto::rpc::ImageReadRequest>(json)
        }
        MessageKind::ImageReadResponse => {
            encode_value::<remote_exec_proto::rpc::ImageReadResponse>(json)
        }
        MessageKind::FileReadRequest => {
            encode_value::<remote_exec_proto::rpc::FileReadRequest>(json)
        }
        MessageKind::FileReadResponse => {
            encode_value::<remote_exec_proto::rpc::FileReadResponse>(json)
        }
        MessageKind::FileWriteRequest => {
            encode_value::<remote_exec_proto::rpc::FileWriteRequest>(json)
        }
        MessageKind::FileWriteResponse => {
            encode_value::<remote_exec_proto::rpc::FileWriteResponse>(json)
        }
        MessageKind::FileEditRequest => {
            encode_value::<remote_exec_proto::rpc::FileEditRequest>(json)
        }
        MessageKind::FileEditResponse => {
            encode_value::<remote_exec_proto::rpc::FileEditResponse>(json)
        }
        MessageKind::ForwardRegisterAck => {
            encode_value::<remote_exec_proto::wire_contract::ForwardRegisterAck>(json)
        }
        MessageKind::ForwardRemoveAck => {
            encode_value::<remote_exec_proto::wire_contract::ForwardRemoveAck>(json)
        }
        MessageKind::ExecTakeover => {
            encode_value::<remote_exec_proto::wire_contract::ExecTakeover>(json)
        }
        MessageKind::ExecGap => encode_value::<remote_exec_proto::wire_contract::GapInfo>(json),
        MessageKind::ExecStop => encode_value::<remote_exec_proto::wire_contract::ExecStop>(json),
        MessageKind::ExecStopped => {
            encode_value::<remote_exec_proto::wire_contract::ExecStopped>(json)
        }
        MessageKind::ExecReadFailure => {
            encode_value::<remote_exec_proto::wire_contract::ExecReadFailure>(json)
        }
        MessageKind::ExecRelease => {
            encode_value::<remote_exec_proto::wire_contract::ExecRelease>(json)
        }
        MessageKind::ExecReleased => {
            encode_value::<remote_exec_proto::wire_contract::ExecReleased>(json)
        }
        MessageKind::TranscriptSealed => {
            encode_value::<remote_exec_proto::wire_contract::TranscriptSealed>(json)
        }
        MessageKind::Activate => encode_value::<remote_exec_proto::wire_contract::Activate>(json),
        MessageKind::Activated => encode_value::<remote_exec_proto::wire_contract::Activated>(json),
        MessageKind::RawData => anyhow::bail!("raw data uses bytes directly"),
    }
}
pub fn decode_json(kind: MessageKind, body: &[u8]) -> anyhow::Result<serde_json::Value> {
    match kind {
        MessageKind::Hello => decode_value::<remote_exec_proto::wire_contract::Hello>(body),
        MessageKind::Welcome => decode_value::<remote_exec_proto::wire_contract::Welcome>(body),
        MessageKind::Error => decode_value::<remote_exec_proto::wire_contract::Error>(body),
        MessageKind::ExecOutputChunk => {
            decode_value::<remote_exec_proto::wire_contract::ExecOutputChunk>(body)
        }
        MessageKind::ExecTerminal => {
            decode_value::<remote_exec_proto::wire_contract::SourceTerminal>(body)
        }
        MessageKind::ExecProgress => {
            decode_value::<remote_exec_proto::wire_contract::ExecProgress>(body)
        }
        MessageKind::ReplayInfo => {
            decode_value::<remote_exec_proto::wire_contract::ReplayInfo>(body)
        }
        MessageKind::TranscriptOpen => {
            decode_value::<remote_exec_proto::wire_contract::TranscriptOpen>(body)
        }
        MessageKind::TranscriptOpenResult => {
            decode_value::<remote_exec_proto::wire_contract::TranscriptOpenResult>(body)
        }
        MessageKind::TranscriptAppendHeader => {
            decode_value::<remote_exec_proto::wire_contract::TranscriptAppendHeader>(body)
        }
        MessageKind::TranscriptAck => {
            decode_value::<remote_exec_proto::wire_contract::TranscriptAck>(body)
        }
        MessageKind::TranscriptRead => {
            decode_value::<remote_exec_proto::wire_contract::TranscriptRead>(body)
        }
        MessageKind::TranscriptReadResult => {
            decode_value::<remote_exec_proto::wire_contract::TranscriptReadResult>(body)
        }
        MessageKind::TranscriptSeal => {
            decode_value::<remote_exec_proto::wire_contract::TranscriptSeal>(body)
        }
        MessageKind::ForwardRegister => {
            decode_value::<remote_exec_proto::wire_contract::ForwardRegister>(body)
        }
        MessageKind::ForwardRemove => {
            decode_value::<remote_exec_proto::wire_contract::ForwardRemove>(body)
        }
        MessageKind::ForwardAccept => {
            decode_value::<remote_exec_proto::wire_contract::ForwardAccept>(body)
        }
        MessageKind::ForwardDial => {
            decode_value::<remote_exec_proto::wire_contract::ForwardDial>(body)
        }
        MessageKind::DatagramHeader => {
            decode_value::<remote_exec_proto::wire_contract::DatagramHeader>(body)
        }
        MessageKind::ExportOpen => {
            decode_value::<remote_exec_proto::wire_contract::ExportOpen>(body)
        }
        MessageKind::Roots => decode_value::<remote_exec_proto::wire_contract::Roots>(body),
        MessageKind::ImportOpen => {
            decode_value::<remote_exec_proto::wire_contract::ImportOpen>(body)
        }
        MessageKind::TransferAccept => {
            decode_value::<remote_exec_proto::wire_contract::TransferAccept>(body)
        }
        MessageKind::RootStart => decode_value::<remote_exec_proto::wire_contract::RootStart>(body),
        MessageKind::EntryStart => {
            decode_value::<remote_exec_proto::wire_contract::EntryStart>(body)
        }
        MessageKind::EntryEnd => decode_value::<remote_exec_proto::wire_contract::EntryEnd>(body),
        MessageKind::TransferComplete => {
            decode_value::<remote_exec_proto::wire_contract::TransferComplete>(body)
        }
        MessageKind::ExecOpen => decode_value::<remote_exec_proto::wire_contract::ExecOpen>(body),
        MessageKind::ExecOpened => {
            decode_value::<remote_exec_proto::wire_contract::ExecControlResponse>(body)
        }
        MessageKind::ExecWriteRequest => {
            decode_value::<remote_exec_proto::wire_contract::ExecWriteRequest>(body)
        }
        MessageKind::ExecWriteResponse => {
            decode_value::<remote_exec_proto::wire_contract::ExecControlResponse>(body)
        }
        MessageKind::PatchApplyRequest => {
            decode_value::<remote_exec_proto::rpc::PatchApplyRequest>(body)
        }
        MessageKind::PatchApplyResponse => {
            decode_value::<remote_exec_proto::rpc::PatchApplyResponse>(body)
        }
        MessageKind::ImageReadRequest => {
            decode_value::<remote_exec_proto::rpc::ImageReadRequest>(body)
        }
        MessageKind::ImageReadResponse => {
            decode_value::<remote_exec_proto::rpc::ImageReadResponse>(body)
        }
        MessageKind::FileReadRequest => {
            decode_value::<remote_exec_proto::rpc::FileReadRequest>(body)
        }
        MessageKind::FileReadResponse => {
            decode_value::<remote_exec_proto::rpc::FileReadResponse>(body)
        }
        MessageKind::FileWriteRequest => {
            decode_value::<remote_exec_proto::rpc::FileWriteRequest>(body)
        }
        MessageKind::FileWriteResponse => {
            decode_value::<remote_exec_proto::rpc::FileWriteResponse>(body)
        }
        MessageKind::FileEditRequest => {
            decode_value::<remote_exec_proto::rpc::FileEditRequest>(body)
        }
        MessageKind::FileEditResponse => {
            decode_value::<remote_exec_proto::rpc::FileEditResponse>(body)
        }
        MessageKind::ForwardRegisterAck => {
            decode_value::<remote_exec_proto::wire_contract::ForwardRegisterAck>(body)
        }
        MessageKind::ForwardRemoveAck => {
            decode_value::<remote_exec_proto::wire_contract::ForwardRemoveAck>(body)
        }
        MessageKind::ExecTakeover => {
            decode_value::<remote_exec_proto::wire_contract::ExecTakeover>(body)
        }
        MessageKind::ExecGap => decode_value::<remote_exec_proto::wire_contract::GapInfo>(body),
        MessageKind::ExecStop => decode_value::<remote_exec_proto::wire_contract::ExecStop>(body),
        MessageKind::ExecStopped => {
            decode_value::<remote_exec_proto::wire_contract::ExecStopped>(body)
        }
        MessageKind::ExecReadFailure => {
            decode_value::<remote_exec_proto::wire_contract::ExecReadFailure>(body)
        }
        MessageKind::ExecRelease => {
            decode_value::<remote_exec_proto::wire_contract::ExecRelease>(body)
        }
        MessageKind::ExecReleased => {
            decode_value::<remote_exec_proto::wire_contract::ExecReleased>(body)
        }
        MessageKind::TranscriptSealed => {
            decode_value::<remote_exec_proto::wire_contract::TranscriptSealed>(body)
        }
        MessageKind::Activate => decode_value::<remote_exec_proto::wire_contract::Activate>(body),
        MessageKind::Activated => decode_value::<remote_exec_proto::wire_contract::Activated>(body),
        MessageKind::RawData => anyhow::bail!("raw data uses bytes directly"),
    }
}

/// Tests deliberately sending invalid typed requests still send malformed TLV.
pub fn encode_request<T: Serialize>(kind: MessageKind, request: &T) -> Vec<u8> {
    encode_json(kind, serde_json::to_value(request).unwrap()).unwrap_or_else(|_| vec![0])
}

pub async fn write_json<W: remote_exec_mux::FrameWrite + ?Sized, T: Serialize>(
    writer: &mut W,
    kind: MessageKind,
    value: &T,
) -> Result<(), remote_exec_mux::FrameError> {
    remote_exec_mux::write_frame(writer, kind, &encode_request(kind, value)).await
}

pub async fn read_json<R: remote_exec_mux::FrameRead + ?Sized, T: DeserializeOwned>(
    reader: &mut R,
) -> anyhow::Result<(MessageKind, T)> {
    let (kind, body) = remote_exec_mux::read_frame(reader).await?;
    Ok((kind, serde_json::from_value(decode_json(kind, &body)?)?))
}

pub async fn read_response_json<T: DeserializeOwned>(
    stream: &mut remote_exec_mux::MuxStream,
    request_kind: MessageKind,
) -> Result<T, remote_exec_mux::RpcError> {
    use remote_exec_proto::generated::messages::{RpcOperation, message};
    let guard = stream.abort_guard();
    let (kind, body) = remote_exec_mux::read_frame(stream).await?;
    if kind == MessageKind::Error {
        let wire = remote_exec_proto::message_codec::decode::<message::Error>(
            &body,
            stream.protocol_minor(),
        )
        .map_err(|error| remote_exec_mux::RpcError::Protocol(error.to_string()))?;
        guard.disarm();
        return Err(remote_exec_mux::RpcError::Remote(
            remote_exec_mux::wire_to_domain(&wire),
        ));
    }
    let expected = match request_kind {
        MessageKind::ExecOpen => MessageKind::ExecOpened,
        MessageKind::ExecRelease => MessageKind::ExecReleased,
        other => RpcOperation::from_request_kind(other)
            .expect("fixture request must have a response")
            .response_kind(),
    };
    if kind != expected {
        return Err(remote_exec_mux::RpcError::Protocol(format!(
            "expected {}, received {}",
            expected.name(),
            kind.name()
        )));
    }
    let value = decode_json(expected, &body)
        .map_err(|error| remote_exec_mux::RpcError::Protocol(error.to_string()))?;
    let result = serde_json::from_value(value)
        .map_err(|error| remote_exec_mux::RpcError::Protocol(error.to_string()));
    if result.is_ok() {
        guard.disarm();
    }
    result
}

/// Typed baseline decode for protocol tests, without a JSON intermediate.
pub fn decode<T: Value>(body: &[u8]) -> Result<T, value::CodecError> {
    value::decode(body, 0)
}

pub fn encode<T: Value>(value: &T) -> Result<Vec<u8>, value::CodecError> {
    value::encode(value, 0)
}
