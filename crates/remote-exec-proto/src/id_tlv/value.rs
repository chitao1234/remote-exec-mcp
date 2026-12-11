//! Typed values used by the generated codecs; no intermediate object tree.

use super::{read_uvarint, write_uvarint};

#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
pub enum CodecError {
    #[error("invalid ID-TLV framing: {0:?}")]
    Framing(super::Error),
    #[error("duplicate field {0}")]
    DuplicateField(u32),
    #[error("missing required field {0}")]
    MissingField(u32),
    #[error("invalid typed ID-TLV value")]
    InvalidValue,
    #[error("value is unavailable at protocol minor {0}")]
    UnsupportedMinor(u16),
    #[error("unknown closed enum value {0}")]
    UnknownVariant(u64),
    #[error("message body exceeds its envelope limit")]
    TooLarge,
}

impl From<super::Error> for CodecError {
    fn from(value: super::Error) -> Self {
        Self::Framing(value)
    }
}

pub trait Value: Sized {
    fn check_minor(&self, _minor: u16) -> Result<(), CodecError> {
        Ok(())
    }
    fn value_len(&self, _minor: u16) -> usize;
    fn write_value(&self, output: &mut Vec<u8>, _minor: u16);
    fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError>;
}

/// A byte string, distinct from a counted array of typed elements.
#[derive(Debug, Default, Clone, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(transparent)]
pub struct Binary(pub Vec<u8>);

impl Value for Binary {
    fn value_len(&self, _minor: u16) -> usize {
        self.0.len()
    }
    fn write_value(&self, output: &mut Vec<u8>, _minor: u16) {
        output.extend_from_slice(&self.0);
    }
    fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
        Ok(Self(bytes.to_vec()))
    }
}

pub fn encode<T: Value>(value: &T, minor: u16) -> Result<Vec<u8>, CodecError> {
    encode_sized(value, minor, value.value_len(minor))
}

pub(crate) fn encode_sized<T: Value>(
    value: &T,
    minor: u16,
    length: usize,
) -> Result<Vec<u8>, CodecError> {
    value.check_minor(minor)?;
    let mut output = Vec::with_capacity(length);
    value.write_value(&mut output, minor);
    debug_assert_eq!(output.len(), length);
    Ok(output)
}

pub fn decode<T: Value>(bytes: &[u8], minor: u16) -> Result<T, CodecError> {
    T::read_value(bytes, minor)
}

pub fn varint_len(value: u64) -> usize {
    ((64 - value.leading_zeros()).max(1) as usize).div_ceil(7)
}

pub fn field_len<T: Value>(id: u32, value: &T, minor: u16) -> usize {
    let length = value.value_len(minor);
    varint_len(u64::from(id)) + varint_len(length as u64) + length
}

pub fn field<T: Value>(output: &mut Vec<u8>, id: u32, value: &T, minor: u16) {
    write_uvarint(output, u64::from(id));
    write_uvarint(output, value.value_len(minor) as u64);
    value.write_value(output, minor);
}

pub fn scalar(bytes: &[u8]) -> Result<u64, CodecError> {
    let mut offset = 0;
    let value = read_uvarint(bytes, &mut offset)?;
    if offset != bytes.len() {
        return Err(CodecError::InvalidValue);
    }
    Ok(value)
}

macro_rules! unsigned {
    ($($ty:ty),*) => {$ (
        impl Value for $ty {
            fn value_len(&self, _minor: u16) -> usize { varint_len(u64::from(*self)) }
            fn write_value(&self, output: &mut Vec<u8>, _minor: u16) { write_uvarint(output, u64::from(*self)); }
            fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
                Self::try_from(scalar(bytes)?).map_err(|_| CodecError::InvalidValue)
            }
        }
    )*};
}
unsigned!(u8, u16, u32, u64);

fn zigzag(value: i64) -> u64 {
    ((value as u64) << 1) ^ ((value >> 63) as u64)
}

macro_rules! signed {
    ($($ty:ty),*) => {$ (
        impl Value for $ty {
            fn value_len(&self, _minor: u16) -> usize { varint_len(zigzag(i64::from(*self))) }
            fn write_value(&self, output: &mut Vec<u8>, _minor: u16) { write_uvarint(output, zigzag(i64::from(*self))); }
            fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
                let raw = scalar(bytes)?;
                let value = ((raw >> 1) as i64) ^ -((raw & 1) as i64);
                Self::try_from(value).map_err(|_| CodecError::InvalidValue)
            }
        }
    )*};
}
signed!(i32, i64);

impl Value for bool {
    fn value_len(&self, _minor: u16) -> usize {
        1
    }
    fn write_value(&self, output: &mut Vec<u8>, _minor: u16) {
        output.push(u8::from(*self));
    }
    fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
        match bytes {
            [0] => Ok(false),
            [1] => Ok(true),
            _ => Err(CodecError::InvalidValue),
        }
    }
}

impl Value for f64 {
    fn value_len(&self, _minor: u16) -> usize {
        8
    }
    fn write_value(&self, output: &mut Vec<u8>, _minor: u16) {
        output.extend_from_slice(&self.to_le_bytes());
    }
    fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
        Ok(Self::from_le_bytes(
            bytes.try_into().map_err(|_| CodecError::InvalidValue)?,
        ))
    }
}

impl Value for String {
    fn value_len(&self, _minor: u16) -> usize {
        self.len()
    }
    fn write_value(&self, output: &mut Vec<u8>, _minor: u16) {
        output.extend_from_slice(self.as_bytes());
    }
    fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
        std::str::from_utf8(bytes)
            .map(str::to_owned)
            .map_err(|_| CodecError::InvalidValue)
    }
}

impl<const N: usize> Value for [u8; N] {
    fn value_len(&self, _minor: u16) -> usize {
        N
    }
    fn write_value(&self, output: &mut Vec<u8>, _minor: u16) {
        output.extend_from_slice(self);
    }
    fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
        bytes.try_into().map_err(|_| CodecError::InvalidValue)
    }
}

/// Reserve only a small initial backing allocation from an untrusted count.
/// Validated elements may grow the collection normally; this is not a wire
/// count limit. A single element larger than the budget still needs one slot.
pub(crate) fn initial_capacity<T>(count: usize) -> usize {
    const INITIAL_BYTES: usize = 64 * 1024;
    count.min((INITIAL_BYTES / std::mem::size_of::<T>().max(1)).max(1))
}

// Each array element has a length, including empty messages. This bounds its
// count by the enclosing bytes, but decoded elements can be much larger than
// their wire representation, so the count must not drive a full preallocation.
impl<T: Value> Value for Vec<T> {
    fn check_minor(&self, minor: u16) -> Result<(), CodecError> {
        for value in self {
            value.check_minor(minor)?;
        }
        Ok(())
    }
    fn value_len(&self, minor: u16) -> usize {
        varint_len(self.len() as u64)
            + self
                .iter()
                .map(|value| {
                    let length = value.value_len(minor);
                    varint_len(length as u64) + length
                })
                .sum::<usize>()
    }
    fn write_value(&self, output: &mut Vec<u8>, minor: u16) {
        write_uvarint(output, self.len() as u64);
        for value in self {
            write_uvarint(output, value.value_len(minor) as u64);
            value.write_value(output, minor);
        }
    }
    fn read_value(bytes: &[u8], minor: u16) -> Result<Self, CodecError> {
        let mut offset = 0;
        let count = usize::try_from(read_uvarint(bytes, &mut offset)?)
            .map_err(|_| CodecError::InvalidValue)?;
        if count > bytes.len() - offset {
            return Err(CodecError::InvalidValue);
        }
        let mut values = Vec::with_capacity(initial_capacity::<T>(count));
        for _ in 0..count {
            let length = usize::try_from(read_uvarint(bytes, &mut offset)?)
                .map_err(|_| CodecError::InvalidValue)?;
            if length > bytes.len() - offset {
                return Err(CodecError::InvalidValue);
            }
            values.push(T::read_value(&bytes[offset..offset + length], minor)?);
            offset += length;
        }
        if offset != bytes.len() {
            return Err(CodecError::InvalidValue);
        }
        Ok(values)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn scalar_bounds_and_arrays_consume_their_entire_payload() {
        for value in [i64::MIN, -129, -1, 0, 127, i64::MAX] {
            assert_eq!(
                decode::<i64>(&encode(&value, 0).unwrap(), 0).unwrap(),
                value
            );
        }
        for bytes in [&[2][..], &[0, 0][..], &[][..]] {
            assert!(decode::<bool>(bytes, 0).is_err());
        }
        assert!(decode::<u8>(&encode(&256u16, 0).unwrap(), 0).is_err());
        assert!(decode::<i32>(&encode(&i64::MAX, 0).unwrap(), 0).is_err());
        assert!(decode::<String>(&[0xed, 0xa0, 0x80], 0).is_err());
        let strings = vec![String::new(), "hello".into(), "中文".into()];
        assert_eq!(
            decode::<Vec<String>>(&encode(&strings, 0).unwrap(), 0).unwrap(),
            strings
        );
        for bytes in [&[255, 255, 127][..], &[1, 4, b'a'][..], &[0, 0][..]] {
            assert!(decode::<Vec<String>>(bytes, 0).is_err());
        }
    }
}
