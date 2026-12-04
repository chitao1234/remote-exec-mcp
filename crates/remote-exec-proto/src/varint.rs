//! Canonical unsigned varint primitives shared by ID-TLV and envelope framing.

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum DecodeError {
    Truncated,
    NonCanonical,
    Overflow,
}

pub(crate) fn write_u64(out: &mut Vec<u8>, mut value: u64) {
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

pub(crate) fn read_u64(bytes: &[u8], offset: &mut usize) -> Result<u64, DecodeError> {
    let mut value = 0u64;
    for index in 0..10 {
        let byte = *bytes.get(*offset).ok_or(DecodeError::Truncated)?;
        *offset += 1;
        if index == 9 && byte > 1 {
            return Err(DecodeError::Overflow);
        }
        value |= u64::from(byte & 0x7f) << (index * 7);
        if byte & 0x80 == 0 {
            if index > 0 && byte == 0 {
                return Err(DecodeError::NonCanonical);
            }
            return Ok(value);
        }
    }
    Err(DecodeError::Overflow)
}

#[cfg(test)]
mod tests {
    use super::{DecodeError, read_u64, write_u64};

    #[test]
    fn canonical_boundaries_round_trip() {
        for value in [0, 1, 127, 128, 16_383, 16_384, u32::MAX as u64, u64::MAX] {
            let mut bytes = Vec::new();
            write_u64(&mut bytes, value);
            let mut offset = 0;
            assert_eq!(read_u64(&bytes, &mut offset), Ok(value));
            assert_eq!(offset, bytes.len());
        }
    }

    #[test]
    fn malformed_prefixes_are_distinguished() {
        assert_eq!(read_u64(&[0x81, 0], &mut 0), Err(DecodeError::NonCanonical));
        assert_eq!(read_u64(&[0x80], &mut 0), Err(DecodeError::Truncated));
        assert_eq!(
            read_u64(
                &[0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2],
                &mut 0
            ),
            Err(DecodeError::Overflow)
        );
        assert_eq!(read_u64(&[0x80; 10], &mut 0), Err(DecodeError::Overflow));
    }
}
