//! Protocol preface and minor negotiation; value layouts come from the shared schema.

use crate::generated::contract::{
    MAX_PROTOCOL_MINOR, MIN_PROTOCOL_MINOR, PROTOCOL_MAGIC, PROTOCOL_MAJOR, PROTOCOL_PREFACE_LEN,
};
use crate::generated::messages::message::WELCOME_PROTOCOL_MINOR_FIELD_ID;
use crate::id_tlv::{
    Reader,
    value::{self, CodecError, Value},
};
use crate::wire_contract::{Hello, Welcome};
pub const PREFACE_LEN: usize = PROTOCOL_PREFACE_LEN;

#[derive(Debug, PartialEq, Eq, thiserror::Error)]
pub enum HandshakeCodecError {
    #[error("truncated protocol preface: received {received} bytes, expected {PREFACE_LEN}")]
    TruncatedPreface { received: usize },
    #[error(
        "invalid protocol magic: received {received:02x?}, expected {PROTOCOL_MAGIC:02x?} (REXIDTLV)"
    )]
    InvalidMagic { received: [u8; 8] },
    #[error("unsupported protocol major: received {received}, expected {PROTOCOL_MAJOR}")]
    UnsupportedMajor { received: u16 },
    #[error("invalid protocol minor range: received {min}..={max}, expected minimum <= maximum")]
    InvalidMinorRange { min: u16, max: u16 },
    #[error(
        "unsupported protocol minor range: received {peer_min}..={peer_max}, expected overlap with {local_min}..={local_max}"
    )]
    NoCommonMinor {
        peer_min: u16,
        peer_max: u16,
        local_min: u16,
        local_max: u16,
    },
    #[error(
        "unsupported protocol minor: received {received}, expected {MIN_PROTOCOL_MINOR}..={MAX_PROTOCOL_MINOR}"
    )]
    UnsupportedMinor { received: u16 },
    #[error(transparent)]
    Codec(#[from] CodecError),
}

/// Hello is always baseline encoded; only its range advertises later minors.
pub fn encode_hello(hello: &Hello) -> Result<Vec<u8>, HandshakeCodecError> {
    validate_hello_range(hello)?;
    Ok(with_preface(value::encode(hello, 0)?))
}
pub fn decode_hello(bytes: &[u8]) -> Result<Hello, HandshakeCodecError> {
    let hello: Hello = value::decode(prefaced_body(bytes)?, 0)?;
    validate_hello_range(&hello)?;
    Ok(hello)
}

fn validate_hello_range(hello: &Hello) -> Result<(), HandshakeCodecError> {
    if hello.min_minor > hello.max_minor {
        return Err(HandshakeCodecError::InvalidMinorRange {
            min: hello.min_minor,
            max: hello.max_minor,
        });
    }
    Ok(())
}
pub fn negotiate_minor(hello: &Hello) -> Result<u16, HandshakeCodecError> {
    negotiate_minor_range(
        hello.min_minor,
        hello.max_minor,
        MIN_PROTOCOL_MINOR,
        MAX_PROTOCOL_MINOR,
    )
}

fn negotiate_minor_range(
    peer_min: u16,
    peer_max: u16,
    local_min: u16,
    local_max: u16,
) -> Result<u16, HandshakeCodecError> {
    let min = peer_min.max(local_min);
    let max = peer_max.min(local_max);
    if min > max {
        return Err(HandshakeCodecError::NoCommonMinor {
            peer_min,
            peer_max,
            local_min,
            local_max,
        });
    }
    Ok(max)
}

pub fn validate_welcome_minor(minor: u16) -> Result<(), HandshakeCodecError> {
    if (MIN_PROTOCOL_MINOR..=MAX_PROTOCOL_MINOR).contains(&minor) {
        Ok(())
    } else {
        Err(HandshakeCodecError::UnsupportedMinor { received: minor })
    }
}

pub fn encode_welcome(welcome: &Welcome) -> Result<Vec<u8>, HandshakeCodecError> {
    validate_welcome_minor(welcome.protocol_minor)?;
    Ok(with_preface(value::encode(
        welcome,
        welcome.protocol_minor,
    )?))
}
pub fn decode_welcome(bytes: &[u8]) -> Result<Welcome, HandshakeCodecError> {
    let body = prefaced_body(bytes)?;
    // The selected minor is a required baseline field. Read it before decoding
    // the metadata so its optional additions use the negotiated minor too.
    let mut reader = Reader::new(body);
    let minor = loop {
        let item = reader
            .next_field()
            .map_err(CodecError::from)?
            .ok_or(CodecError::MissingField(WELCOME_PROTOCOL_MINOR_FIELD_ID))?;
        if item.id == WELCOME_PROTOCOL_MINOR_FIELD_ID {
            break u16::read_value(item.payload, 0)?;
        }
    };
    validate_welcome_minor(minor)?;
    Ok(value::decode(body, minor)?)
}

fn with_preface(mut body: Vec<u8>) -> Vec<u8> {
    let mut result = Vec::with_capacity(PREFACE_LEN + body.len());
    result.extend_from_slice(&protocol_preface());
    result.append(&mut body);
    result
}

/// The live protocol format and major shared by bootstrap and mux handshakes.
pub fn protocol_preface() -> [u8; PREFACE_LEN] {
    let mut bytes = [0u8; PREFACE_LEN];
    bytes[..8].copy_from_slice(PROTOCOL_MAGIC);
    bytes[8..].copy_from_slice(&PROTOCOL_MAJOR.to_le_bytes());
    bytes
}

pub fn prefaced_body(bytes: &[u8]) -> Result<&[u8], HandshakeCodecError> {
    if bytes.len() < PREFACE_LEN {
        return Err(HandshakeCodecError::TruncatedPreface {
            received: bytes.len(),
        });
    }
    let received = bytes[..8].try_into().unwrap();
    if &received != PROTOCOL_MAGIC {
        return Err(HandshakeCodecError::InvalidMagic { received });
    }
    let major = u16::from_le_bytes([bytes[8], bytes[9]]);
    if major != PROTOCOL_MAJOR {
        return Err(HandshakeCodecError::UnsupportedMajor { received: major });
    }
    Ok(&bytes[PREFACE_LEN..])
}

#[cfg(test)]
mod tests {
    use super::{
        HandshakeCodecError, PREFACE_LEN, decode_hello, decode_welcome, encode_hello,
        encode_welcome, negotiate_minor,
    };
    use crate::generated::contract::{MAX_PROTOCOL_MINOR, MIN_PROTOCOL_MINOR, PROTOCOL_MAGIC};
    use crate::wire_contract::{Hello, InstanceId, Welcome};

    fn welcome() -> Welcome {
        serde_json::from_str(include_str!("../tests/fixtures/wire/welcome.json")).unwrap()
    }

    #[test]
    fn hello_has_preface_and_round_trips_minor_range() {
        let hello = Hello {
            min_minor: MIN_PROTOCOL_MINOR,
            max_minor: MIN_PROTOCOL_MINOR,
            broker_id: "broker-a".into(),
        };
        let encoded = encode_hello(&hello).unwrap();
        assert_eq!(&encoded[..8], PROTOCOL_MAGIC);
        assert_eq!(decode_hello(&encoded).unwrap(), hello);
    }

    #[test]
    fn hello_bootstrap_encoding_is_independent_of_the_advertised_minor_range() {
        let hello = Hello {
            min_minor: 2,
            max_minor: 7,
            broker_id: "broker-newer".into(),
        };
        let wire = encode_hello(&hello).unwrap();
        assert_eq!(
            &wire[PREFACE_LEN..],
            crate::id_tlv::value::encode(&hello, 0).unwrap()
        );
        assert_eq!(decode_hello(&wire).unwrap(), hello);
    }

    #[test]
    fn welcome_round_trips_nested_metadata_without_json_wire_data() {
        let mut value = welcome();
        value.protocol_minor = MIN_PROTOCOL_MINOR;
        value.instance_id = InstanceId([9; 16]);
        let encoded = encode_welcome(&value).unwrap();
        assert_eq!(decode_welcome(&encoded).unwrap(), value);
    }

    #[test]
    fn minor_negotiation_uses_highest_common_value() {
        assert_eq!(super::negotiate_minor_range(0, 4, 2, 5), Ok(4));
        let hello = Hello {
            min_minor: 0,
            max_minor: 4,
            broker_id: "broker-a".into(),
        };
        assert_eq!(negotiate_minor(&hello), Ok(MAX_PROTOCOL_MINOR));
        let unsupported = Hello {
            min_minor: MAX_PROTOCOL_MINOR + 1,
            max_minor: 4,
            broker_id: hello.broker_id,
        };
        assert!(matches!(
            negotiate_minor(&unsupported),
            Err(HandshakeCodecError::NoCommonMinor { .. })
        ));
    }

    #[test]
    fn preface_major_and_duplicate_known_fields_are_rejected() {
        let hello = Hello {
            min_minor: 0,
            max_minor: 0,
            broker_id: "broker-a".into(),
        };
        let mut encoded = encode_hello(&hello).unwrap();
        let major = super::PROTOCOL_MAJOR ^ 1;
        encoded[8..PREFACE_LEN].copy_from_slice(&major.to_le_bytes());
        let error = decode_hello(&encoded).unwrap_err();
        assert_eq!(
            error,
            HandshakeCodecError::UnsupportedMajor { received: major }
        );
        assert_eq!(
            error.to_string(),
            format!(
                "unsupported protocol major: received {major}, expected {}",
                super::PROTOCOL_MAJOR
            )
        );

        let mut duplicate = encode_hello(&hello).unwrap();
        let mut payload = duplicate[10..].to_vec();
        payload.extend_from_slice(&[3, 1, b'x']);
        duplicate.truncate(10);
        duplicate.extend_from_slice(&payload);
        assert!(matches!(
            decode_hello(&duplicate),
            Err(HandshakeCodecError::Codec(
                crate::id_tlv::value::CodecError::DuplicateField(3)
            ))
        ));
    }
}
