//! Small private-store framing and lossless TLV records.
//!
//! Each store owns its magic and schema version. This is not a wire protocol or
//! a durability layer: callers still own their existing replace/commit boundary.

use std::collections::BTreeMap;
use std::io::{self, Read};
use std::path::Path;

use super::value::{Value, decode, encode};

pub const MAX_METADATA_BYTES: usize = 256 * 1024 * 1024;
const HEADER_BYTES: usize = 12;

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}

pub fn read_file(path: &Path) -> io::Result<Vec<u8>> {
    let file = std::fs::File::open(path)?;
    if file.metadata()?.len() > MAX_METADATA_BYTES as u64 {
        return Err(invalid("private metadata exceeds the file size limit"));
    }
    let mut bytes = Vec::new();
    file.take(MAX_METADATA_BYTES as u64 + 1)
        .read_to_end(&mut bytes)?;
    if bytes.len() > MAX_METADATA_BYTES {
        return Err(invalid("private metadata exceeds the file size limit"));
    }
    Ok(bytes)
}

pub fn decode_file<'a>(
    bytes: &'a [u8],
    magic: &[u8; 8],
    major: u16,
) -> io::Result<(u16, &'a [u8])> {
    if bytes.len() < HEADER_BYTES || &bytes[..8] != magic {
        return Err(invalid(
            "unsupported private metadata format; existing records require explicit migration",
        ));
    }
    let found_major = u16::from_le_bytes([bytes[8], bytes[9]]);
    if found_major != major {
        return Err(invalid(format!(
            "unsupported private metadata major {found_major}; expected {major}; existing records require explicit migration"
        )));
    }
    if bytes.len() > MAX_METADATA_BYTES {
        return Err(invalid("private metadata exceeds the file size limit"));
    }
    Ok((
        u16::from_le_bytes([bytes[10], bytes[11]]),
        &bytes[HEADER_BYTES..],
    ))
}

pub fn encode_file(magic: &[u8; 8], major: u16, minor: u16, body: &[u8]) -> io::Result<Vec<u8>> {
    if body.len() > MAX_METADATA_BYTES - HEADER_BYTES {
        return Err(invalid("private metadata exceeds the file size limit"));
    }
    let mut bytes = Vec::with_capacity(HEADER_BYTES + body.len());
    bytes.extend_from_slice(magic);
    bytes.extend_from_slice(&major.to_le_bytes());
    bytes.extend_from_slice(&minor.to_le_bytes());
    bytes.extend_from_slice(body);
    Ok(bytes)
}

/// Original payloads, including unknown fields, survive read/modify/write.
/// This is private metadata attached to its owning record, never a second
/// authority for any session, cursor, or result.
#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct Record(BTreeMap<u32, Vec<u8>>);

impl Record {
    pub fn decode(bytes: &[u8]) -> io::Result<Self> {
        let mut fields = BTreeMap::new();
        let mut reader = super::Reader::new(bytes);
        while let Some(field) = reader
            .next_field()
            .map_err(|error| invalid(format!("invalid metadata TLV: {error:?}")))?
        {
            if fields.insert(field.id, field.payload.to_vec()).is_some() {
                return Err(invalid(format!("duplicate metadata field {}", field.id)));
            }
        }
        Ok(Self(fields))
    }

    pub fn required<T: Value>(&self, id: u32) -> io::Result<T> {
        self.optional(id)?
            .ok_or_else(|| invalid(format!("missing metadata field {id}")))
    }

    // Stored values contain every locally known field, without wire-minor gating.
    // This store's header versions its schema independently.
    pub fn optional<T: Value>(&self, id: u32) -> io::Result<Option<T>> {
        self.0
            .get(&id)
            .map(|bytes| {
                decode(bytes, u16::MAX)
                    .map_err(|error| invalid(format!("invalid metadata field {id}: {error}")))
            })
            .transpose()
    }

    /// Preserve nested future fields when the known typed value is unchanged.
    /// If it changes, refuse to overwrite a payload that this schema cannot
    /// reproduce, rather than silently dropping nested future information.
    pub fn set<T: Value + PartialEq>(&mut self, id: u32, value: &T) -> io::Result<()> {
        if let Some(previous) = self.0.get(&id) {
            let known: T =
                decode(previous, u16::MAX).map_err(|error| invalid(error.to_string()))?;
            if known == *value {
                return Ok(());
            }
            if encode(&known, u16::MAX).map_err(|error| invalid(error.to_string()))? != *previous {
                return Err(invalid(format!(
                    "cannot rewrite metadata field {id} containing unsupported information"
                )));
            }
        }
        self.set_raw(
            id,
            encode(value, u16::MAX).map_err(|error| invalid(error.to_string()))?,
        );
        Ok(())
    }

    /// Nested store records have already preserved their own unknown fields.
    pub fn set_raw(&mut self, id: u32, payload: Vec<u8>) {
        self.0.insert(id, payload);
    }

    pub fn remove(&mut self, id: u32) {
        self.0.remove(&id);
    }

    pub fn encode(&self) -> io::Result<Vec<u8>> {
        let mut writer = super::Writer::new();
        for (id, payload) in &self.0 {
            writer
                .field(*id, payload)
                .map_err(|error| invalid(format!("invalid metadata TLV: {error:?}")))?;
        }
        Ok(writer.into_inner())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn headers_reject_old_formats_and_major_but_accept_minor() {
        let bytes = encode_file(b"TESTMETA", 1, 7, b"payload").unwrap();
        assert_eq!(
            decode_file(&bytes, b"TESTMETA", 1).unwrap(),
            (7, &b"payload"[..])
        );
        assert!(
            decode_file(&bytes, b"TESTMETA", 2)
                .unwrap_err()
                .to_string()
                .contains("major 1")
        );
        assert!(decode_file(br#"{"version":1}"#, b"TESTMETA", 1).is_err());
        assert!(decode_file(&bytes[..10], b"TESTMETA", 1).is_err());
    }

    #[test]
    fn records_preserve_unknown_payload_and_reject_duplicate_fields() {
        let mut record = Record::default();
        record.set(1, &42u64).unwrap();
        record.set_raw(700, vec![0, 255, 128, 1]);
        let mut restored = Record::decode(&record.encode().unwrap()).unwrap();
        restored.set(1, &43u64).unwrap();
        assert_eq!(restored.0.get(&700), record.0.get(&700));
        assert!(Record::decode(&[1, 1, 0, 1, 1, 1]).is_err());
        assert!(Record::decode(&[1, 2, 0]).is_err());
    }

    #[test]
    fn changed_typed_submessages_cannot_discard_unknown_nested_information() {
        let value = crate::wire_contract::ExecOutputChunk {
            from_offset: 7,
            text: "output".into(),
        };
        let mut nested = Record::decode(&encode(&value, u16::MAX).unwrap()).unwrap();
        nested.set_raw(500, vec![0, 255, 1]);
        let original = nested.encode().unwrap();
        let mut record = Record::default();
        record.set_raw(1, original.clone());
        record.set(1, &value).unwrap();
        assert_eq!(
            record.required::<super::super::value::Binary>(1).unwrap().0,
            original
        );
        let mut changed = value;
        changed.from_offset += 1;
        assert!(
            record
                .set(1, &changed)
                .unwrap_err()
                .to_string()
                .contains("unsupported information")
        );
        assert_eq!(
            record.required::<super::super::value::Binary>(1).unwrap().0,
            original
        );
    }
}
