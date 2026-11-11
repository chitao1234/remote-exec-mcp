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
    let total = body.len() + 1;
    if total as u64 > limits::MAX_ENVELOPE_BYTES {
        return Err(EnvelopeError::TooLarge);
    }
    let mut out = Vec::with_capacity(total + 10);
    write_varint(&mut out, total as u64);
    out.push(kind.id());
    out.extend_from_slice(body);
    Ok(out)
}

/// Decode one frame. Returns the kind, the body, and the bytes consumed.
pub fn decode_frame(bytes: &[u8]) -> Result<(MessageKind, &[u8], usize), EnvelopeError> {
    let (length, prefix) = read_varint(bytes)?;
    let length = usize::try_from(length).map_err(|_| EnvelopeError::TooLarge)?;
    if length == 0 || length as u64 > limits::MAX_ENVELOPE_BYTES {
        return Err(EnvelopeError::TooLarge);
    }
    let end = prefix.checked_add(length).ok_or(EnvelopeError::TooLarge)?;
    if bytes.len() < end {
        return Err(EnvelopeError::Truncated);
    }
    let kind = MessageKind::from_id(bytes[prefix]).ok_or(EnvelopeError::InvalidKind)?;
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

fn read_varint(bytes: &[u8]) -> Result<(u64, usize), EnvelopeError> {
    let mut value = 0u64;
    let mut shift = 0u32;
    for (index, byte) in bytes.iter().enumerate() {
        if index >= 10 {
            return Err(EnvelopeError::InvalidVarint);
        }
        value |= u64::from(byte & 0x7f) << shift;
        if byte & 0x80 == 0 {
            return Ok((value, index + 1));
        }
        shift += 7;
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
}
