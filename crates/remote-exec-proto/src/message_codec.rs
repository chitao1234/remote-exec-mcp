//! Typed live-message bodies. Framing and stream ownership stay with the caller.

use crate::generated::contract::MessageKind;
use crate::generated::messages::TlvMessage;
use crate::id_tlv::value::{self, CodecError};

/// A kind and body committed together by a generated message descriptor.
pub struct EncodedMessage {
    kind: MessageKind,
    body: Vec<u8>,
}

impl EncodedMessage {
    pub fn kind(&self) -> MessageKind {
        self.kind
    }
    pub fn body(&self) -> &[u8] {
        &self.body
    }
    pub fn into_parts(self) -> (MessageKind, Vec<u8>) {
        (self.kind, self.body)
    }
}

/// Encode a body whose type is fixed by its message descriptor.
///
/// ```compile_fail
/// use remote_exec_proto::{generated::messages::message, message_codec, wire_contract};
/// message_codec::encode::<message::ExecReleased>(&wire_contract::ExecTakeover {}, 0);
/// ```
/// ```compile_fail
/// use remote_exec_proto::{generated::messages::message, message_codec, wire_contract};
/// let hello = wire_contract::Hello { min_minor: 0, max_minor: 0, broker_id: "broker".into() };
/// message_codec::encode::<message::Hello>(&hello, 0);
/// ```
pub fn encode<M: TlvMessage>(value: &M::Payload, minor: u16) -> Result<EncodedMessage, CodecError> {
    Ok(EncodedMessage {
        kind: M::KIND,
        body: value::encode(value, minor)?,
    })
}

pub fn decode<M: TlvMessage>(body: &[u8], minor: u16) -> Result<M::Payload, CodecError> {
    value::decode(body, minor)
}
