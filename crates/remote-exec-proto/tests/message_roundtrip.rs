use remote_exec_proto::{
    envelope::{decode_frame, encode_frame},
    generated::{
        contract::{MAX_PROTOCOL_MINOR, MessageKind},
        messages::{TlvMessage, message},
    },
    handshake, message_codec,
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
