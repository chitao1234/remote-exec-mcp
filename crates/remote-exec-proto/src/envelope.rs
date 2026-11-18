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
    write_varint(&mut out, total as u64);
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

fn write_varint(out: &mut Vec<u8>, mut value: u64) {
    loop {
        let mut byte = (value & 0x7f) as u8;
        value >>= 7;
        if value != 0 {
            byte |= 0x80;
        }
        out.push(byte);
        if value == 0 {
            break;
        }
    }
}

/// Decode and bound the canonical envelope length prefix shared by buffered and async readers.
pub fn decode_length(bytes: &[u8]) -> Result<(usize, usize), EnvelopeError> {
    let mut value = 0u64;
    for (index, &byte) in bytes.iter().enumerate() {
        if index >= 10 || (index == 9 && byte > 1) {
            return Err(EnvelopeError::InvalidVarint);
        }
        value |= u64::from(byte & 0x7f) << (index * 7);
        if byte & 0x80 == 0 {
            if index > 0 && byte == 0 {
                return Err(EnvelopeError::InvalidVarint);
            }
            if value == 0 || value > limits::MAX_MESSAGE_BYTES {
                return Err(EnvelopeError::TooLarge);
            }
            let length = usize::try_from(value).map_err(|_| EnvelopeError::TooLarge)?;
            return Ok((length, index + 1));
        }
    }
    Err(EnvelopeError::Truncated)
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
    fn image_envelope_allowance_does_not_expand_other_message_types() {
        let large_body = 20 * 1024 * 1024;
        let header = super::encode_header(MessageKind::ImageReadResponse, large_body).unwrap();
        assert_eq!(super::decode_length(&header).unwrap().0, large_body + 1);
        assert_eq!(decode_frame(&header), Err(EnvelopeError::Truncated));
        for kind in [
            MessageKind::RawData,
            MessageKind::PatchApplyRequest,
            MessageKind::FileReadComplete,
        ] {
            assert_eq!(
                super::encode_header(kind, large_body),
                Err(EnvelopeError::TooLarge)
            );
            let mut wrong_kind = header.clone();
            *wrong_kind.last_mut().unwrap() = kind.id();
            assert_eq!(decode_frame(&wrong_kind), Err(EnvelopeError::TooLarge));
        }
        assert_eq!(
            super::encode_header(MessageKind::ImageReadResponse, 32 * 1024 * 1024),
            Err(EnvelopeError::TooLarge)
        );
    }
}
