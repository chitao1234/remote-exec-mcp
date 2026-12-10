//! Typed live-message bodies. Framing and stream ownership stay with the caller.

use crate::generated::contract::MessageKind;
use crate::generated::messages::TlvMessage;
use crate::id_tlv::value::{self, CodecError, Value};
use bytes::Bytes;
use std::collections::VecDeque;

/// Owned, immutable payload ranges. Splitting a payload does not copy its bytes.
#[derive(Debug, Default)]
pub struct MessageBody {
    chunks: VecDeque<Bytes>,
}

impl MessageBody {
    pub fn new(bytes: impl Into<Bytes>) -> Self {
        let bytes = bytes.into();
        Self {
            chunks: if bytes.is_empty() {
                VecDeque::new()
            } else {
                VecDeque::from([bytes])
            },
        }
    }
    pub fn from_chunks(chunks: impl IntoIterator<Item = Bytes>) -> Self {
        Self {
            chunks: chunks
                .into_iter()
                .filter(|chunk| !chunk.is_empty())
                .collect(),
        }
    }
    pub fn len(&self) -> usize {
        self.chunks.iter().map(Bytes::len).sum()
    }
    pub fn is_empty(&self) -> bool {
        self.chunks.is_empty()
    }
    pub fn into_chunks(self) -> VecDeque<Bytes> {
        self.chunks
    }
}

/// Generated only for messages whose large payload can retain its allocation.
pub trait OwnedPayload {
    fn into_message_body(self, minor: u16) -> Result<MessageBody, CodecError>;
}

pub struct OwnedMessage {
    kind: MessageKind,
    body: MessageBody,
}

impl OwnedMessage {
    pub fn kind(&self) -> MessageKind {
        self.kind
    }
    pub fn body_mut(&mut self) -> &mut MessageBody {
        &mut self.body
    }
}

pub fn encode_owned<M: TlvMessage>(
    value: M::Payload,
    minor: u16,
) -> Result<OwnedMessage, CodecError>
where
    M::Payload: OwnedPayload,
{
    check_size::<M>(&value, minor)?;
    Ok(OwnedMessage {
        kind: M::KIND,
        body: value.into_message_body(minor)?,
    })
}

/// A kind and body committed together by a generated message descriptor.
pub struct EncodedMessage {
    kind: MessageKind,
    body: Vec<u8>,
}

impl From<EncodedMessage> for OwnedMessage {
    fn from(message: EncodedMessage) -> Self {
        Self {
            kind: message.kind,
            body: MessageBody::new(message.body),
        }
    }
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
    let length = check_size::<M>(value, minor)?;
    Ok(EncodedMessage {
        kind: M::KIND,
        body: value::encode_sized(value, minor, length)?,
    })
}

fn check_size<M: TlvMessage>(value: &M::Payload, minor: u16) -> Result<usize, CodecError> {
    let length = value.value_len(minor);
    if length >= M::KIND.max_envelope_bytes() as usize {
        return Err(CodecError::TooLarge);
    }
    Ok(length)
}

pub fn decode<M: TlvMessage>(body: &[u8], minor: u16) -> Result<M::Payload, CodecError> {
    value::decode(body, minor)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::messages::Message;

    struct Oversized;

    impl Value for Oversized {
        fn value_len(&self, _: u16) -> usize {
            MessageKind::ExecOutputChunk.max_envelope_bytes() as usize
        }

        fn write_value(&self, _: &mut Vec<u8>, _: u16) {
            panic!("oversized payload must be rejected before encoding");
        }

        fn read_value(_: &[u8], _: u16) -> Result<Self, CodecError> {
            unreachable!()
        }
    }

    impl OwnedPayload for Oversized {
        fn into_message_body(self, _: u16) -> Result<MessageBody, CodecError> {
            panic!("oversized payload must be rejected before ownership transfer");
        }
    }

    struct MessageLimit;

    impl Message for MessageLimit {
        type Payload = Oversized;
        const KIND: MessageKind = MessageKind::ExecOutputChunk;
    }

    impl TlvMessage for MessageLimit {}

    #[test]
    fn oversized_typed_bodies_are_rejected_before_materializing_the_message() {
        assert!(matches!(
            encode::<MessageLimit>(&Oversized, 0),
            Err(CodecError::TooLarge)
        ));
        assert!(matches!(
            encode_owned::<MessageLimit>(Oversized, 0),
            Err(CodecError::TooLarge)
        ));
    }
}
