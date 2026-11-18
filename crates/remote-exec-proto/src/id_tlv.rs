//! Low-level ID-TLV field framing shared by generated protocol codecs.

pub mod extensions;
pub mod store;
pub mod value;

/// Malformed or out-of-bounds ID-TLV data.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Error {
    FieldIdZero,
    FieldIdOutOfRange,
    LengthOutOfRange,
    Truncated,
    NonCanonicalVarint,
    VarintOverflow,
}

/// One field borrowing its payload from the original message buffer.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Field<'a> {
    pub id: u32,
    pub payload: &'a [u8],
}

/// Encodes TLVs as `field_id:uvarint | payload_len:uvarint | payload`.
#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct Writer {
    bytes: Vec<u8>,
}

impl Writer {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn with_capacity(capacity: usize) -> Self {
        Self {
            bytes: Vec::with_capacity(capacity),
        }
    }

    pub fn field(&mut self, id: u32, payload: &[u8]) -> Result<(), Error> {
        if id == 0 {
            return Err(Error::FieldIdZero);
        }
        let length = u64::try_from(payload.len()).map_err(|_| Error::LengthOutOfRange)?;
        write_uvarint(&mut self.bytes, u64::from(id));
        write_uvarint(&mut self.bytes, length);
        self.bytes.extend_from_slice(payload);
        Ok(())
    }

    pub fn into_inner(self) -> Vec<u8> {
        self.bytes
    }

    pub fn as_slice(&self) -> &[u8] {
        &self.bytes
    }
}

/// Incremental view over a bounded TLV sequence. Payloads borrow from input.
pub struct Reader<'a> {
    bytes: &'a [u8],
    offset: usize,
}

impl<'a> Reader<'a> {
    pub fn new(bytes: &'a [u8]) -> Self {
        Self { bytes, offset: 0 }
    }

    pub fn next_field(&mut self) -> Result<Option<Field<'a>>, Error> {
        if self.offset == self.bytes.len() {
            return Ok(None);
        }
        let raw_id = read_uvarint(self.bytes, &mut self.offset)?;
        if raw_id == 0 {
            return Err(Error::FieldIdZero);
        }
        let id = u32::try_from(raw_id).map_err(|_| Error::FieldIdOutOfRange)?;
        let raw_length = read_uvarint(self.bytes, &mut self.offset)?;
        let length = usize::try_from(raw_length).map_err(|_| Error::LengthOutOfRange)?;
        let end = self
            .offset
            .checked_add(length)
            .ok_or(Error::LengthOutOfRange)?;
        if end > self.bytes.len() {
            return Err(Error::Truncated);
        }
        let payload = &self.bytes[self.offset..end];
        self.offset = end;
        Ok(Some(Field { id, payload }))
    }

    pub fn is_empty(&self) -> bool {
        self.offset == self.bytes.len()
    }
}

pub fn write_uvarint(out: &mut Vec<u8>, mut value: u64) {
    while value >= 0x80 {
        out.push((value as u8) | 0x80);
        value >>= 7;
    }
    out.push(value as u8);
}

pub fn read_uvarint(bytes: &[u8], offset: &mut usize) -> Result<u64, Error> {
    let mut value = 0u64;
    for index in 0..10 {
        let byte = *bytes.get(*offset).ok_or(Error::Truncated)?;
        *offset += 1;
        if index == 9 && byte > 1 {
            return Err(Error::VarintOverflow);
        }
        value |= u64::from(byte & 0x7f) << (index * 7);
        if byte & 0x80 == 0 {
            if index > 0 && byte == 0 {
                return Err(Error::NonCanonicalVarint);
            }
            return Ok(value);
        }
    }
    Err(Error::VarintOverflow)
}

#[cfg(test)]
mod tests {
    use super::{Error, Reader, Writer, read_uvarint, write_uvarint};

    #[test]
    fn uvarint_boundaries_are_canonical() {
        for value in [0, 1, 127, 128, 16_383, 16_384, u32::MAX as u64, u64::MAX] {
            let mut bytes = Vec::new();
            write_uvarint(&mut bytes, value);
            let mut offset = 0;
            assert_eq!(read_uvarint(&bytes, &mut offset), Ok(value));
            assert_eq!(offset, bytes.len());
        }
        assert_eq!(
            read_uvarint(&[0x81, 0x00], &mut 0),
            Err(Error::NonCanonicalVarint)
        );
        assert_eq!(read_uvarint(&[0x80], &mut 0), Err(Error::Truncated));
        assert_eq!(
            read_uvarint(
                &[0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2],
                &mut 0
            ),
            Err(Error::VarintOverflow)
        );
    }

    #[test]
    fn field_round_trip_and_truncation_checks() {
        let mut writer = Writer::new();
        writer.field(1, &[7]).unwrap();
        writer.field(2, b"hi").unwrap();
        assert_eq!(writer.as_slice(), &[1, 1, 7, 2, 2, b'h', b'i']);

        let mut reader = Reader::new(writer.as_slice());
        assert_eq!(
            reader.next_field().unwrap().unwrap(),
            super::Field {
                id: 1,
                payload: &[7]
            }
        );
        assert_eq!(
            reader.next_field().unwrap().unwrap(),
            super::Field {
                id: 2,
                payload: b"hi"
            }
        );
        assert_eq!(reader.next_field(), Ok(None));
        assert_eq!(Writer::new().field(0, b""), Err(Error::FieldIdZero));

        assert_eq!(Reader::new(&[1, 2, 7]).next_field(), Err(Error::Truncated));
        assert_eq!(Reader::new(&[0, 0]).next_field(), Err(Error::FieldIdZero));
        assert_eq!(Reader::new(&[1, 0x80]).next_field(), Err(Error::Truncated));
    }
}
