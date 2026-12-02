use remote_exec_proto::{
    envelope::{decode_frame, encode_frame},
    generated::{
        contract::{MAX_PROTOCOL_MINOR, MessageKind},
        messages::{TlvMessage, message},
    },
    handshake,
    id_tlv::Reader,
    id_tlv::value::CodecError,
    message_codec,
};
use serde::{Serialize, de::DeserializeOwned};
use serde_json::Value;
use std::sync::LazyLock;

static SAMPLES: LazyLock<Value> = LazyLock::new(|| {
    serde_json::from_str(include_str!("fixtures/message_roundtrip.json")).unwrap()
});

fn samples(name: &str) -> impl Iterator<Item = Value> {
    SAMPLES[name].as_array().unwrap().iter().cloned()
}

fn tlv_roundtrip<M: TlvMessage>(name: &str)
where
    M::Payload: Serialize + DeserializeOwned,
{
    for fixture in samples(name) {
        let payload: M::Payload = serde_json::from_value(fixture.clone())
            .unwrap_or_else(|error| panic!("{name} fixture: {error}"));
        for minor in M::KIND.since_minor()..=MAX_PROTOCOL_MINOR {
            let encoded = message_codec::encode::<M>(&payload, minor).unwrap();
            assert_eq!(encoded.kind(), M::KIND);
            let decoded = message_codec::decode::<M>(encoded.body(), minor).unwrap();
            if minor == MAX_PROTOCOL_MINOR {
                assert_eq!(serde_json::to_value(&decoded).unwrap(), fixture, "{name}");
            }
            assert_eq!(
                message_codec::encode::<M>(&decoded, minor).unwrap().body(),
                encoded.body(),
                "{name} minor {minor}"
            );
        }
    }
}

fn uvarint(mut value: u64) -> Vec<u8> {
    let mut bytes = Vec::new();
    while value >= 0x80 {
        bytes.push((value as u8) | 0x80);
        value >>= 7;
    }
    bytes.push(value as u8);
    bytes
}

fn tlv_duplicate_field_rejections<M: TlvMessage>(name: &str)
where
    M::Payload: Serialize + DeserializeOwned,
{
    let legacy_id = match M::KIND {
        MessageKind::FileReadRequest => Some(4),
        MessageKind::FileWriteStart => Some(3),
        MessageKind::FileEditRequest => Some(5),
        _ => None,
    };
    for fixture in samples(name) {
        let payload: M::Payload = serde_json::from_value(fixture.clone())
            .unwrap_or_else(|error| panic!("{name} fixture: {error}"));
        let encoded = message_codec::encode::<M>(&payload, MAX_PROTOCOL_MINOR).unwrap();
        let body = encoded.body().to_vec();
        if let Some(id) = legacy_id {
            // Old peers require this trailing u64. New peers skip the payload,
            // even when it cannot be decoded as a u64.
            let mut field = vec![id as u8, 4];
            field.extend(uvarint(4 * 1024 * 1024));
            let mut other = body.strip_suffix(field.as_slice()).unwrap().to_vec();
            assert!(message_codec::decode::<M>(&other, MAX_PROTOCOL_MINOR).is_ok());
            other.extend([id as u8, 0]);
            assert!(message_codec::decode::<M>(&other, MAX_PROTOCOL_MINOR).is_ok());
        }
        let mut reader = Reader::new(&body);
        while let Some(field) = reader.next_field().unwrap() {
            if Some(field.id) == legacy_id {
                continue;
            }
            let mut malformed = body.clone();
            malformed.extend(uvarint(u64::from(field.id)));
            malformed.extend(uvarint(field.payload.len() as u64));
            malformed.extend_from_slice(field.payload);
            match message_codec::decode::<M>(&malformed, MAX_PROTOCOL_MINOR) {
                Err(CodecError::DuplicateField(id)) => assert_eq!(id, field.id, "{name}"),
                // Enum payloads reject a duplicated variant tag as an invalid
                // payload rather than DuplicateField; either way it must fail.
                Err(_) => {}
                Ok(_) => panic!("{name} accepted duplicate field {}", field.id),
            }
        }
    }
}

fn bootstrap_roundtrip<T: Serialize + DeserializeOwned>(
    name: &str,
    encode: fn(&T) -> Result<Vec<u8>, handshake::HandshakeCodecError>,
    decode: fn(&[u8]) -> Result<T, handshake::HandshakeCodecError>,
) {
    for fixture in samples(name) {
        let payload = serde_json::from_value(fixture.clone()).unwrap();
        let decoded = decode(&encode(&payload).unwrap()).unwrap();
        assert_eq!(serde_json::to_value(decoded).unwrap(), fixture, "{name}");
    }
}

fn raw_roundtrip() {
    let payload = b"\x00\xff\x80";
    let wire = encode_frame(MessageKind::RawData, payload).unwrap();
    assert_eq!(wire, [4, MessageKind::RawData.id(), 0, 255, 128]);
    let (kind, body, read) = decode_frame(&wire).unwrap();
    assert_eq!(
        (kind, body, read),
        (MessageKind::RawData, payload.as_slice(), wire.len())
    );
}

include!("fixtures/generated_message_roundtrip.rs");
