//! JSON fixtures for codec conformance tests; behavior tests use `wire`.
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
        assert!(
            encode_wire_body_json(MessageKind::FileReadRequest, serde_json::json!({}), 0,).is_err()
        );
    }
}
