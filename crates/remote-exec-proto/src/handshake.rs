//! Binary codec for the connection handshake.

use crate::generated::contract::{
    MAX_PROTOCOL_MINOR, MIN_PROTOCOL_MINOR, PROTOCOL_MAGIC, PROTOCOL_MAJOR,
};
use crate::id_tlv::{Error as TlvError, Reader, Writer, read_uvarint, write_uvarint};
use crate::rpc::{DaemonIdentity, TargetCapabilities, TargetInfoResponse};
use crate::wire_contract::{ExecYieldPolicy, ExecYieldTime, Hello, InstanceId, Welcome};

const PREFACE_LEN: usize = 10;
const HELLO_FIELDS: usize = 4;
const WELCOME_FIELDS: usize = 6;
const METADATA_FIELDS: usize = 17;
const POLICY_FIELDS: usize = 4;
const YIELD_TIME_FIELDS: usize = 4;

#[derive(Debug, PartialEq, Eq, thiserror::Error)]
pub enum HandshakeCodecError {
    #[error("unsupported protocol format or major version")]
    UnsupportedMajor,
    #[error("protocol handshake fields are malformed")]
    Malformed,
    #[error("protocol minor range does not overlap")]
    NoCommonMinor,
    #[error("ID-TLV decoding failed: {0:?}")]
    Tlv(TlvError),
}

/// Encode the fixed format identifier and major before the Hello TLV body.
pub fn encode_hello(hello: &Hello) -> Result<Vec<u8>, HandshakeCodecError> {
    if hello.min_minor > hello.max_minor {
        return Err(HandshakeCodecError::NoCommonMinor);
    }
    let mut writer = Writer::new();
    put_u16(&mut writer, 1, hello.min_minor)?;
    put_u16(&mut writer, 2, hello.max_minor)?;
    put_string(&mut writer, 3, &hello.broker_id)?;
    Ok(with_preface(writer.into_inner()))
}

pub fn decode_hello(bytes: &[u8]) -> Result<Hello, HandshakeCodecError> {
    let fields = Fields::<HELLO_FIELDS>::new(prefaced_body(bytes)?)?;
    let hello = Hello {
        min_minor: get_u16(fields.required(1)?)?,
        max_minor: get_u16(fields.required(2)?)?,
        broker_id: get_string(fields.required(3)?)?,
    };
    if hello.min_minor > hello.max_minor {
        return Err(HandshakeCodecError::NoCommonMinor);
    }
    Ok(hello)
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
        return Err(HandshakeCodecError::NoCommonMinor);
    }
    Ok(max)
}

pub fn validate_welcome_minor(minor: u16) -> Result<(), HandshakeCodecError> {
    if (MIN_PROTOCOL_MINOR..=MAX_PROTOCOL_MINOR).contains(&minor) {
        Ok(())
    } else {
        Err(HandshakeCodecError::NoCommonMinor)
    }
}

pub fn encode_welcome(welcome: &Welcome) -> Result<Vec<u8>, HandshakeCodecError> {
    validate_welcome_minor(welcome.protocol_minor)?;
    let mut writer = Writer::new();
    put_u16(&mut writer, 1, welcome.protocol_minor)?;
    put_string(&mut writer, 2, &welcome.daemon_id)?;
    writer.field(3, &welcome.instance_id.0)?;
    put_string(&mut writer, 4, &welcome.connection_id)?;
    writer.field(5, &encode_metadata(&welcome.metadata)?)?;
    Ok(with_preface(writer.into_inner()))
}

pub fn decode_welcome(bytes: &[u8]) -> Result<Welcome, HandshakeCodecError> {
    let fields = Fields::<WELCOME_FIELDS>::new(prefaced_body(bytes)?)?;
    let protocol_minor = get_u16(fields.required(1)?)?;
    validate_welcome_minor(protocol_minor)?;
    let instance_id = fields.required(3)?;
    if instance_id.len() != 16 {
        return Err(HandshakeCodecError::Malformed);
    }
    let mut id = [0; 16];
    id.copy_from_slice(instance_id);
    Ok(Welcome {
        protocol_minor,
        daemon_id: get_string(fields.required(2)?)?,
        instance_id: InstanceId(id),
        connection_id: get_string(fields.required(4)?)?,
        metadata: decode_metadata(fields.required(5)?)?,
    })
}

fn encode_metadata(value: &TargetInfoResponse) -> Result<Vec<u8>, HandshakeCodecError> {
    let mut writer = Writer::new();
    writer.field(1, &encode_policy(&value.exec_yield_policy)?)?;
    put_string(&mut writer, 2, &value.target)?;
    put_string(&mut writer, 3, &value.daemon_id)?;
    put_string(&mut writer, 4, &value.daemon_instance_id)?;
    put_string(&mut writer, 5, &value.identity.daemon_version)?;
    put_string(&mut writer, 6, &value.identity.hostname)?;
    put_string(&mut writer, 7, &value.identity.platform)?;
    put_string(&mut writer, 8, &value.identity.arch)?;
    put_bool(&mut writer, 9, value.capabilities.supports_exec)?;
    put_bool(&mut writer, 10, value.capabilities.supports_apply_patch)?;
    put_bool(&mut writer, 11, value.capabilities.supports_pty)?;
    put_bool(&mut writer, 12, value.capabilities.supports_port_forward)?;
    put_bool(&mut writer, 13, value.capabilities.supports_file_tools)?;
    put_bool(&mut writer, 14, value.supports_image_read)?;
    put_bool(&mut writer, 15, value.supports_transcript_sink)?;
    put_bool(&mut writer, 16, value.supports_transfer_compression)?;
    Ok(writer.into_inner())
}

fn decode_metadata(bytes: &[u8]) -> Result<TargetInfoResponse, HandshakeCodecError> {
    let fields = Fields::<METADATA_FIELDS>::new(bytes)?;
    Ok(TargetInfoResponse {
        exec_yield_policy: decode_policy(fields.required(1)?)?,
        target: get_string(fields.required(2)?)?,
        daemon_id: get_string(fields.required(3)?)?,
        daemon_instance_id: get_string(fields.required(4)?)?,
        identity: DaemonIdentity {
            daemon_version: get_string(fields.required(5)?)?,
            hostname: get_string(fields.required(6)?)?,
            platform: get_string(fields.required(7)?)?,
            arch: get_string(fields.required(8)?)?,
        },
        capabilities: TargetCapabilities {
            supports_exec: get_bool(fields.required(9)?)?,
            supports_apply_patch: get_bool(fields.required(10)?)?,
            supports_pty: get_bool(fields.required(11)?)?,
            supports_port_forward: get_bool(fields.required(12)?)?,
            supports_file_tools: get_bool(fields.required(13)?)?,
        },
        supports_image_read: get_bool(fields.required(14)?)?,
        supports_transcript_sink: get_bool(fields.required(15)?)?,
        supports_transfer_compression: get_bool(fields.required(16)?)?,
    })
}

fn encode_policy(value: &ExecYieldPolicy) -> Result<Vec<u8>, HandshakeCodecError> {
    let mut writer = Writer::new();
    writer.field(1, &encode_yield_time(value.exec_command)?)?;
    writer.field(2, &encode_yield_time(value.write_stdin_poll)?)?;
    writer.field(3, &encode_yield_time(value.write_stdin_input)?)?;
    Ok(writer.into_inner())
}

fn decode_policy(bytes: &[u8]) -> Result<ExecYieldPolicy, HandshakeCodecError> {
    let fields = Fields::<POLICY_FIELDS>::new(bytes)?;
    Ok(ExecYieldPolicy {
        exec_command: decode_yield_time(fields.required(1)?)?,
        write_stdin_poll: decode_yield_time(fields.required(2)?)?,
        write_stdin_input: decode_yield_time(fields.required(3)?)?,
    })
}

fn encode_yield_time(value: ExecYieldTime) -> Result<Vec<u8>, HandshakeCodecError> {
    let mut writer = Writer::new();
    put_u64(&mut writer, 1, value.default_ms)?;
    put_u64(&mut writer, 2, value.min_ms)?;
    put_u64(&mut writer, 3, value.max_ms)?;
    Ok(writer.into_inner())
}

fn decode_yield_time(bytes: &[u8]) -> Result<ExecYieldTime, HandshakeCodecError> {
    let fields = Fields::<YIELD_TIME_FIELDS>::new(bytes)?;
    Ok(ExecYieldTime {
        default_ms: get_u64(fields.required(1)?)?,
        min_ms: get_u64(fields.required(2)?)?,
        max_ms: get_u64(fields.required(3)?)?,
    })
}

struct Fields<'a, const N: usize> {
    fields: [Option<&'a [u8]>; N],
}

impl<'a, const N: usize> Fields<'a, N> {
    fn new(bytes: &'a [u8]) -> Result<Self, HandshakeCodecError> {
        let mut fields = [None; N];
        let mut reader = Reader::new(bytes);
        while let Some(field) = reader.next_field()? {
            let Ok(index) = usize::try_from(field.id) else {
                continue;
            };
            if index == 0 || index >= N {
                continue;
            }
            if fields[index].replace(field.payload).is_some() {
                return Err(HandshakeCodecError::Malformed);
            }
        }
        Ok(Self { fields })
    }

    fn required(&self, id: usize) -> Result<&'a [u8], HandshakeCodecError> {
        self.fields
            .get(id)
            .copied()
            .flatten()
            .ok_or(HandshakeCodecError::Malformed)
    }
}

fn with_preface(mut body: Vec<u8>) -> Vec<u8> {
    let mut result = Vec::with_capacity(PREFACE_LEN + body.len());
    result.extend_from_slice(PROTOCOL_MAGIC);
    result.extend_from_slice(&PROTOCOL_MAJOR.to_le_bytes());
    result.append(&mut body);
    result
}

fn prefaced_body(bytes: &[u8]) -> Result<&[u8], HandshakeCodecError> {
    if bytes.len() < PREFACE_LEN || &bytes[..8] != PROTOCOL_MAGIC {
        return Err(HandshakeCodecError::UnsupportedMajor);
    }
    let major = u16::from_le_bytes([bytes[8], bytes[9]]);
    if major != PROTOCOL_MAJOR {
        return Err(HandshakeCodecError::UnsupportedMajor);
    }
    Ok(&bytes[PREFACE_LEN..])
}

fn put_string(writer: &mut Writer, id: u32, value: &str) -> Result<(), HandshakeCodecError> {
    writer.field(id, value.as_bytes())?;
    Ok(())
}

fn put_bool(writer: &mut Writer, id: u32, value: bool) -> Result<(), HandshakeCodecError> {
    writer.field(id, &[u8::from(value)])?;
    Ok(())
}

fn put_u16(writer: &mut Writer, id: u32, value: u16) -> Result<(), HandshakeCodecError> {
    put_u64(writer, id, u64::from(value))
}

fn put_u64(writer: &mut Writer, id: u32, value: u64) -> Result<(), HandshakeCodecError> {
    let mut payload = Vec::with_capacity(10);
    write_uvarint(&mut payload, value);
    writer.field(id, &payload)?;
    Ok(())
}

fn get_string(bytes: &[u8]) -> Result<String, HandshakeCodecError> {
    String::from_utf8(bytes.to_vec()).map_err(|_| HandshakeCodecError::Malformed)
}

fn get_bool(bytes: &[u8]) -> Result<bool, HandshakeCodecError> {
    match bytes {
        [0] => Ok(false),
        [1] => Ok(true),
        _ => Err(HandshakeCodecError::Malformed),
    }
}

fn get_u16(bytes: &[u8]) -> Result<u16, HandshakeCodecError> {
    u16::try_from(get_u64(bytes)?).map_err(|_| HandshakeCodecError::Malformed)
}

fn get_u64(bytes: &[u8]) -> Result<u64, HandshakeCodecError> {
    let mut offset = 0;
    let value = read_uvarint(bytes, &mut offset)?;
    if offset != bytes.len() {
        return Err(HandshakeCodecError::Malformed);
    }
    Ok(value)
}

impl From<TlvError> for HandshakeCodecError {
    fn from(error: TlvError) -> Self {
        Self::Tlv(error)
    }
}

#[cfg(test)]
mod tests {
    use super::{
        HandshakeCodecError, decode_hello, decode_welcome, encode_hello, encode_welcome,
        negotiate_minor,
    };
    use crate::generated::contract::{MIN_PROTOCOL_MINOR, PROTOCOL_MAGIC};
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
        assert_eq!(negotiate_minor(&hello), Ok(0));
        let unsupported = Hello {
            min_minor: 1,
            max_minor: 4,
            broker_id: hello.broker_id,
        };
        assert!(matches!(
            negotiate_minor(&unsupported),
            Err(HandshakeCodecError::NoCommonMinor)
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
        encoded[8] = 2;
        assert!(matches!(
            decode_hello(&encoded),
            Err(HandshakeCodecError::UnsupportedMajor)
        ));

        let mut duplicate = encode_hello(&hello).unwrap();
        let mut payload = duplicate[10..].to_vec();
        payload.extend_from_slice(&[3, 1, b'x']);
        duplicate.truncate(10);
        duplicate.extend_from_slice(&payload);
        assert!(matches!(
            decode_hello(&duplicate),
            Err(HandshakeCodecError::Malformed)
        ));
    }
}
