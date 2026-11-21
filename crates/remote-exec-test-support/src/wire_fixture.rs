//! Explicit fixture adapters. Production wire values never pass through JSON.
use remote_exec_proto::{
    generated::contract::MessageKind,
    id_tlv::value::{self, Value},
};
use serde::{Serialize, de::DeserializeOwned};

#[path = "generated/wire_fixture.rs"]
mod dispatch;
pub use dispatch::{decode_typed_body_json, encode_typed_body_json};

fn encode_value<T: Value + DeserializeOwned>(
    json: serde_json::Value,
    minor: u16,
) -> anyhow::Result<Vec<u8>> {
    Ok(value::encode(&serde_json::from_value::<T>(json)?, minor)?)
}
fn decode_value<T: Value + Serialize>(
    body: &[u8],
    minor: u16,
) -> anyhow::Result<serde_json::Value> {
    Ok(serde_json::to_value(value::decode::<T>(body, minor)?)?)
}

/// Encode a JSON fixture as an actual frame body, including bootstrap prefaces.
/// RawData is sent directly through write_frame; it never passes through JSON.
pub fn encode_wire_body_json(
    kind: MessageKind,
    fixture: serde_json::Value,
    minor: u16,
) -> anyhow::Result<Vec<u8>> {
    match kind {
        MessageKind::Hello => Ok(remote_exec_proto::handshake::encode_hello(
            &serde_json::from_value(fixture)?,
        )?),
        MessageKind::Welcome => Ok(remote_exec_proto::handshake::encode_welcome(
            &serde_json::from_value(fixture)?,
        )?),
        other => encode_typed_body_json(other, fixture, minor),
    }
}

/// Decode an actual frame body. Typed-body fixtures use decode_typed_body_json.
pub fn decode_wire_body_json(
    kind: MessageKind,
    body: &[u8],
    minor: u16,
) -> anyhow::Result<serde_json::Value> {
    match kind {
        MessageKind::Hello => Ok(serde_json::to_value(
            remote_exec_proto::handshake::decode_hello(body)?,
        )?),
        MessageKind::Welcome => Ok(serde_json::to_value(
            remote_exec_proto::handshake::decode_welcome(body)?,
        )?),
        other => decode_typed_body_json(other, body, minor),
    }
}

/// Tests deliberately sending invalid typed requests still send malformed TLV.
pub fn encode_request<T: Serialize>(kind: MessageKind, request: &T) -> Vec<u8> {
    encode_wire_body_json(kind, serde_json::to_value(request).unwrap(), 0)
        .unwrap_or_else(|_| vec![0])
}

pub async fn write_json<W: remote_exec_mux::FrameWrite + tokio::io::AsyncWrite, T: Serialize>(
    writer: &mut W,
    kind: MessageKind,
    value: &T,
) -> Result<(), remote_exec_mux::FrameError> {
    if kind == MessageKind::FileWriteStart {
        if let Ok(request) = serde_json::from_value::<remote_exec_proto::rpc::FileWriteRequest>(
            serde_json::to_value(value).expect("serialize file write fixture"),
        ) {
            return remote_exec_mux::file::send_file_write(writer, &request).await;
        }
    }
    if kind == MessageKind::ExecWriteStart {
        if let Ok(request) = serde_json::from_value::<remote_exec_proto::rpc::ExecWriteRequest>(
            serde_json::to_value(value).expect("serialize stdin fixture"),
        ) {
            return remote_exec_mux::exec::send_exec_write(writer, &request).await;
        }
    }
    remote_exec_mux::write_frame(writer, kind, &encode_request(kind, value)).await
}

pub async fn read_response_json<T: DeserializeOwned>(
    stream: &mut remote_exec_mux::MuxStream,
    request_kind: MessageKind,
) -> Result<T, remote_exec_mux::RpcError> {
    use remote_exec_proto::generated::messages::{RpcOperation, message};
    let guard = stream.abort_guard();
    if request_kind == MessageKind::ImageReadRequest {
        let response = remote_exec_mux::image::read_image_response(stream, 20 * 1024 * 1024).await;
        if matches!(&response, Ok(_) | Err(remote_exec_mux::RpcError::Remote(_))) {
            guard.disarm();
        }
        return response.and_then(|response| {
            serde_json::to_value(response)
                .and_then(serde_json::from_value)
                .map_err(|error| remote_exec_mux::RpcError::Protocol(error.to_string()))
        });
    }
    if request_kind == MessageKind::FileReadRequest {
        let response = remote_exec_mux::file::read_file_response(stream, u64::MAX).await;
        if matches!(&response, Ok(_) | Err(remote_exec_mux::RpcError::Remote(_))) {
            guard.disarm();
        }
        return response.and_then(|response| {
            serde_json::to_value(response)
                .and_then(serde_json::from_value)
                .map_err(|error| remote_exec_mux::RpcError::Protocol(error.to_string()))
        });
    }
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
        MessageKind::FileWriteStart => MessageKind::FileWriteResponse,
        MessageKind::ExecWriteStart => MessageKind::ExecWriteResponse,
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
    let value = decode_wire_body_json(expected, &body, stream.protocol_minor())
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bootstrap_typed_bodies_and_prefaced_wire_bodies_are_distinct() {
        for (kind, fixture) in [
            (
                MessageKind::Hello,
                include_str!("../../remote-exec-proto/tests/fixtures/wire/hello.json"),
            ),
            (
                MessageKind::Welcome,
                include_str!("../../remote-exec-proto/tests/fixtures/wire/welcome.json"),
            ),
        ] {
            let fixture: serde_json::Value = serde_json::from_str(fixture).unwrap();
            let typed = encode_typed_body_json(kind, fixture.clone(), 0).unwrap();
            let wire = encode_wire_body_json(kind, fixture.clone(), 0).unwrap();
            assert_eq!(
                remote_exec_proto::handshake::prefaced_body(&wire).unwrap(),
                typed
            );
            assert_eq!(decode_typed_body_json(kind, &typed, 0).unwrap(), fixture);
            assert_eq!(decode_wire_body_json(kind, &wire, 0).unwrap(), fixture);
            assert!(decode_wire_body_json(kind, &typed, 0).is_err());
            assert!(decode_typed_body_json(kind, &wire, 0).is_err());
        }
    }

    #[test]
    fn generated_mapping_keeps_payload_aliases_and_rejects_raw_json() {
        let fixture = serde_json::json!({
            "daemon_session_id": "source", "daemon_instance_id": "instance",
        });
        let opened = encode_typed_body_json(MessageKind::ExecOpened, fixture.clone(), 0).unwrap();
        let written =
            encode_typed_body_json(MessageKind::ExecWriteResponse, fixture.clone(), 0).unwrap();
        assert_eq!(opened, written);
        for kind in [MessageKind::ExecOpened, MessageKind::ExecWriteResponse] {
            assert_eq!(decode_typed_body_json(kind, &opened, 0).unwrap(), fixture);
        }
        assert!(
            encode_typed_body_json(MessageKind::RawData, serde_json::json!([0, 255]), 0).is_err()
        );
        assert!(decode_typed_body_json(MessageKind::RawData, &[0, 255], 0).is_err());
        assert_eq!(
            encode_request(MessageKind::FileReadRequest, &serde_json::json!({})),
            [0]
        );
    }
}
