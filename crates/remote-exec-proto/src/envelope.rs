//! Length-prefixed message envelope for the v2 stream protocol.

use crate::generated::contract::{MessageKind, limits};

/// Envelope decoding failure.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EnvelopeError {
    /// The frame ends before its declared length or varint is complete.
    Truncated,
    /// The frame length is zero or exceeds the configured maximum.
    TooLarge,
    /// The message kind is not known.
    InvalidKind,
    /// The varint is malformed or overlong.
    InvalidVarint,
}

/// Encode a message as `varint(kind + body len) | kind | body`.
pub fn encode_frame(kind: MessageKind, body: &[u8]) -> Result<Vec<u8>, EnvelopeError> {
    let mut out = encode_header(kind, body.len())?;
    out.reserve(body.len());
    out.extend_from_slice(body);
    Ok(out)
}

/// The small prefix is independent of the owned message payload.
pub fn encode_header(kind: MessageKind, body_len: usize) -> Result<Vec<u8>, EnvelopeError> {
    let total = body_len.checked_add(1).ok_or(EnvelopeError::TooLarge)?;
    if total as u64 > kind.max_envelope_bytes() {
        return Err(EnvelopeError::TooLarge);
    }
    let mut out = Vec::with_capacity(11);
    crate::varint::write_u64(&mut out, total as u64);
    out.push(kind.id());
    Ok(out)
}

/// Decode one frame. Returns the kind, the body, and the bytes consumed.
pub fn decode_frame(bytes: &[u8]) -> Result<(MessageKind, &[u8], usize), EnvelopeError> {
    let (length, prefix) = decode_length(bytes)?;
    let kind = MessageKind::from_id(*bytes.get(prefix).ok_or(EnvelopeError::Truncated)?)
        .ok_or(EnvelopeError::InvalidKind)?;
    if length as u64 > kind.max_envelope_bytes() {
        return Err(EnvelopeError::TooLarge);
    }
    let end = prefix.checked_add(length).ok_or(EnvelopeError::TooLarge)?;
    if bytes.len() < end {
        return Err(EnvelopeError::Truncated);
    }
    Ok((kind, &bytes[prefix + 1..end], end))
}

/// Decode and bound the canonical envelope length prefix shared by buffered and async readers.
pub fn decode_length(bytes: &[u8]) -> Result<(usize, usize), EnvelopeError> {
    let mut prefix = 0;
    let value = crate::varint::read_u64(bytes, &mut prefix).map_err(|error| match error {
        crate::varint::DecodeError::Truncated => EnvelopeError::Truncated,
        crate::varint::DecodeError::NonCanonical | crate::varint::DecodeError::Overflow => {
            EnvelopeError::InvalidVarint
        }
    })?;
    if value == 0 || value > limits::MAX_MESSAGE_BYTES {
        return Err(EnvelopeError::TooLarge);
    }
    let length = usize::try_from(value).map_err(|_| EnvelopeError::TooLarge)?;
    Ok((length, prefix))
}

#[cfg(test)]
mod tests {
    use super::{EnvelopeError, decode_frame, encode_frame};
    use crate::generated::contract::MessageKind;

    #[test]
    fn hello_frame_has_a_stable_prefix() {
        let frame = encode_frame(MessageKind::Hello, b"{}").unwrap();
        assert_eq!(frame, vec![0x03, 0x01, b'{', b'}']);
    }

    #[test]
    fn multi_byte_length_round_trips() {
        let body = vec![0x5a; 200];
        let frame = encode_frame(MessageKind::RawData, &body).unwrap();
        assert_eq!(frame[0], 0xc9);
        assert_eq!(frame[1], 0x01);
        let (kind, decoded, consumed) = decode_frame(&frame).unwrap();
        assert_eq!(kind, MessageKind::RawData);
        assert_eq!(decoded, body.as_slice());
        assert_eq!(consumed, frame.len());
    }

    #[test]
    fn truncated_and_unknown_frames_are_rejected() {
        assert_eq!(decode_frame(&[]), Err(EnvelopeError::Truncated));
        assert_eq!(
            decode_frame(&[0x05, 0x01, 0x00]),
            Err(EnvelopeError::Truncated)
        );
        assert_eq!(
            decode_frame(&[0x02, 0xfe, 0x00]),
            Err(EnvelopeError::InvalidKind)
        );
        assert_eq!(decode_frame(&[0x00]), Err(EnvelopeError::TooLarge));
    }

    #[test]
    fn length_prefix_maps_shared_varint_errors_to_envelope_errors() {
        assert_eq!(super::decode_length(&[0x80]), Err(EnvelopeError::Truncated));
        assert_eq!(
            super::decode_length(&[0x81, 0]),
            Err(EnvelopeError::InvalidVarint)
        );
        assert_eq!(
            super::decode_length(&[0x80; 10]),
            Err(EnvelopeError::InvalidVarint)
        );
        assert_eq!(
            super::decode_length(&[0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2]),
            Err(EnvelopeError::InvalidVarint)
        );
    }

    #[test]
    fn images_use_the_same_envelope_limit_as_other_messages() {
        for kind in [
            MessageKind::RawData,
            MessageKind::ImageReadComplete,
            MessageKind::PatchApplyRequest,
        ] {
            assert_eq!(
                super::encode_header(kind, 20 * 1024 * 1024),
                Err(EnvelopeError::TooLarge)
            );
        }
        // The retired whole-image response must not be accepted in protocol 7.
        assert_eq!(decode_frame(&[1, 41]), Err(EnvelopeError::InvalidKind));
    }
}
