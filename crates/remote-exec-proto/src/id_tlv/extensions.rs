//! Open string-key context with validated binary values instead of a dynamic tree.
//!
//! Known composite values are canonicalized once at the edge. Forwarding and
//! re-encoding only copy their payload; future value kinds remain opaque.

use std::collections::BTreeMap;

use super::value::{CodecError, Value, decode, encode, varint_len};
use super::{read_uvarint, write_uvarint};

pub const NULL: u8 = 0;
pub const BOOL: u8 = 1;
pub const UINT: u8 = 2;
pub const SINT: u8 = 3;
pub const FLOAT64: u8 = 4;
pub const STRING: u8 = 5;
pub const BYTES: u8 = 6;
pub const ARRAY: u8 = 7;
pub const MAP: u8 = 8;
const MAX_DEPTH: usize = 64;

/// A validated, canonical value. Unknown kinds retain their exact payload bytes.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ExtensionValue {
    kind: u8,
    payload: Vec<u8>,
}

impl Default for ExtensionValue {
    fn default() -> Self {
        Self::null()
    }
}

impl ExtensionValue {
    pub fn from_raw(kind: u8, payload: &[u8]) -> Result<Self, CodecError> {
        Ok(Self {
            kind,
            payload: canonical_payload(kind, payload, 0)?,
        })
    }
    pub fn null() -> Self {
        Self {
            kind: NULL,
            payload: Vec::new(),
        }
    }
    pub fn boolean(value: bool) -> Self {
        Self::scalar(BOOL, value)
    }
    pub fn uint(value: u64) -> Self {
        Self::scalar(UINT, value)
    }
    pub fn sint(value: i64) -> Self {
        Self::scalar(SINT, value)
    }
    pub fn float64(value: f64) -> Self {
        Self::scalar(FLOAT64, value)
    }
    pub fn string(value: impl Into<String>) -> Self {
        Self {
            kind: STRING,
            payload: value.into().into_bytes(),
        }
    }
    pub fn bytes(value: impl Into<Vec<u8>>) -> Self {
        Self {
            kind: BYTES,
            payload: value.into(),
        }
    }
    pub fn array(values: &[Self]) -> Result<Self, CodecError> {
        let mut payload = Vec::new();
        write_uvarint(&mut payload, values.len() as u64);
        for value in values {
            value.write_value(&mut payload, 0);
        }
        Self::from_raw(ARRAY, &payload)
    }
    pub fn map(values: &Extensions) -> Result<Self, CodecError> {
        Self::from_raw(MAP, &encode(values, 0)?)
    }
    pub fn kind(&self) -> u8 {
        self.kind
    }
    pub fn payload(&self) -> &[u8] {
        &self.payload
    }
    pub fn as_bool(&self) -> Option<bool> {
        self.typed(BOOL)
    }
    pub fn as_uint(&self) -> Option<u64> {
        self.typed(UINT)
    }
    pub fn as_sint(&self) -> Option<i64> {
        self.typed(SINT)
    }
    pub fn as_float64(&self) -> Option<f64> {
        self.typed(FLOAT64)
    }
    pub fn as_str(&self) -> Option<&str> {
        (self.kind == STRING).then(|| std::str::from_utf8(&self.payload).expect("validated string"))
    }
    pub fn as_bytes(&self) -> Option<&[u8]> {
        (self.kind == BYTES).then_some(&self.payload)
    }
    fn scalar<T: Value>(kind: u8, value: T) -> Self {
        Self {
            kind,
            payload: encode(&value, 0).expect("scalar encoding cannot fail"),
        }
    }
    fn typed<T: Value>(&self, kind: u8) -> Option<T> {
        (self.kind == kind).then(|| decode(&self.payload, 0).expect("validated scalar"))
    }

    /// Explicit MCP/diagnostic adapter; wire codecs do not call this method.
    pub fn to_json(&self) -> serde_json::Value {
        use serde_json::Value as Json;
        match self.kind {
            NULL => Json::Null,
            BOOL => Json::Bool(self.as_bool().expect("validated bool")),
            UINT => Json::from(self.as_uint().expect("validated uint")),
            SINT => Json::from(self.as_sint().expect("validated sint")),
            FLOAT64 => serde_json::Number::from_f64(self.as_float64().expect("validated f64"))
                .map(Json::Number)
                .unwrap_or_else(|| self.tagged_json()),
            STRING => Json::from(self.as_str().expect("validated string")),
            ARRAY => {
                let mut cursor = Cursor::new(&self.payload);
                let count = cursor.count(2).expect("validated array");
                let mut values = Vec::with_capacity(count);
                for _ in 0..count {
                    let (kind, raw) = cursor.value().expect("validated array value");
                    values.push(
                        Self {
                            kind,
                            payload: raw.to_vec(),
                        }
                        .to_json(),
                    );
                }
                Json::Array(values)
            }
            MAP => Extensions::read_value(&self.payload, 0)
                .expect("validated map")
                .to_json(),
            _ => self.tagged_json(),
        }
    }
    fn tagged_json(&self) -> serde_json::Value {
        serde_json::json!({"$id_tlv": {"kind": self.kind, "payload": self.payload}})
    }
    /// Converts ordinary JSON values. Objects always remain maps; the diagnostic
    /// `$id_tlv` presentation is not interpreted as an input control structure.
    pub fn from_json(value: &serde_json::Value) -> Result<Self, CodecError> {
        Self::from_json_at(value, 0)
    }
    fn from_json_at(value: &serde_json::Value, depth: usize) -> Result<Self, CodecError> {
        if depth > MAX_DEPTH {
            return Err(CodecError::InvalidValue);
        }
        use serde_json::Value as Json;
        Ok(match value {
            Json::Null => Self::null(),
            Json::Bool(value) => Self::boolean(*value),
            Json::Number(value) => {
                if let Some(value) = value.as_u64() {
                    Self::uint(value)
                } else if let Some(value) = value.as_i64() {
                    Self::sint(value)
                } else {
                    Self::float64(value.as_f64().ok_or(CodecError::InvalidValue)?)
                }
            }
            Json::String(value) => Self::string(value.clone()),
            Json::Array(values) => {
                let values = values
                    .iter()
                    .map(|value| Self::from_json_at(value, depth + 1))
                    .collect::<Result<Vec<_>, _>>()?;
                Self::array(&values)?
            }
            Json::Object(values) => {
                let mut entries = Extensions::new();
                for (key, value) in values {
                    entries.insert(key.clone(), Self::from_json_at(value, depth + 1)?);
                }
                Self::map(&entries)?
            }
        })
    }
}

impl Value for ExtensionValue {
    fn value_len(&self, _minor: u16) -> usize {
        1 + varint_len(self.payload.len() as u64) + self.payload.len()
    }
    fn write_value(&self, output: &mut Vec<u8>, _minor: u16) {
        output.push(self.kind);
        write_uvarint(output, self.payload.len() as u64);
        output.extend_from_slice(&self.payload);
    }
    fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
        let mut cursor = Cursor::new(bytes);
        let (kind, payload) = cursor.value()?;
        cursor.end()?;
        Self::from_raw(kind, payload)
    }
}

/// Sorted keys and flat opaque payloads. Normal updates never build JSON values.
#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct Extensions(BTreeMap<String, ExtensionValue>);

// JSON exists only at explicit public/persistence adapters while those stores
// are migrated. The binary Value implementation below never calls serde.
impl serde::Serialize for Extensions {
    fn serialize<S: serde::Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        self.to_json().serialize(serializer)
    }
}
impl<'de> serde::Deserialize<'de> for Extensions {
    fn deserialize<D: serde::Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        let json = serde_json::Value::deserialize(deserializer)?;
        Self::from_json_object(&json).map_err(serde::de::Error::custom)
    }
}
impl schemars::JsonSchema for Extensions {
    fn schema_name() -> std::borrow::Cow<'static, str> {
        "ErrorExtensions".into()
    }
    fn json_schema(generator: &mut schemars::SchemaGenerator) -> schemars::Schema {
        <serde_json::Value as schemars::JsonSchema>::json_schema(generator)
    }
}

impl Extensions {
    pub fn new() -> Self {
        Self::default()
    }
    pub fn is_empty(&self) -> bool {
        self.0.is_empty()
    }
    pub fn len(&self) -> usize {
        self.0.len()
    }
    pub fn get(&self, key: &str) -> Option<&ExtensionValue> {
        self.0.get(key)
    }
    pub fn insert(
        &mut self,
        key: impl Into<String>,
        value: ExtensionValue,
    ) -> Option<ExtensionValue> {
        self.0.insert(key.into(), value)
    }
    pub fn remove(&mut self, key: &str) -> Option<ExtensionValue> {
        self.0.remove(key)
    }
    pub fn iter(&self) -> impl ExactSizeIterator<Item = (&str, &ExtensionValue)> {
        self.0.iter().map(|(key, value)| (key.as_str(), value))
    }
    pub fn to_json(&self) -> serde_json::Value {
        serde_json::Value::Object(
            self.0
                .iter()
                .map(|(key, value)| (key.clone(), value.to_json()))
                .collect(),
        )
    }
    /// Legacy/public boundary adapter. An absent/null details value is empty.
    pub fn from_json_object(value: &serde_json::Value) -> Result<Self, CodecError> {
        if value.is_null() {
            return Ok(Self::new());
        }
        let object = value.as_object().ok_or(CodecError::InvalidValue)?;
        let mut values = Self::new();
        for (key, value) in object {
            values.insert(key.clone(), ExtensionValue::from_json(value)?);
        }
        Ok(values)
    }
}

impl Value for Extensions {
    fn value_len(&self, minor: u16) -> usize {
        varint_len(self.0.len() as u64)
            + self
                .0
                .iter()
                .map(|(key, value)| {
                    varint_len(key.len() as u64) + key.len() + value.value_len(minor)
                })
                .sum::<usize>()
    }
    fn write_value(&self, output: &mut Vec<u8>, minor: u16) {
        write_uvarint(output, self.0.len() as u64);
        for (key, value) in &self.0 {
            write_uvarint(output, key.len() as u64);
            output.extend_from_slice(key.as_bytes());
            value.write_value(output, minor);
        }
    }
    fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
        let mut cursor = Cursor::new(bytes);
        let count = cursor.count(3)?;
        let mut values = Self::new();
        for _ in 0..count {
            let key = cursor.string()?;
            let (kind, raw) = cursor.value()?;
            if values
                .insert(key.to_owned(), ExtensionValue::from_raw(kind, raw)?)
                .is_some()
            {
                return Err(CodecError::InvalidValue);
            }
        }
        cursor.end()?;
        Ok(values)
    }
}

struct Cursor<'a> {
    bytes: &'a [u8],
    offset: usize,
}
impl<'a> Cursor<'a> {
    fn new(bytes: &'a [u8]) -> Self {
        Self { bytes, offset: 0 }
    }
    fn take(&mut self, length: usize) -> Result<&'a [u8], CodecError> {
        if length > self.bytes.len() - self.offset {
            return Err(CodecError::InvalidValue);
        }
        let start = self.offset;
        self.offset += length;
        Ok(&self.bytes[start..self.offset])
    }
    fn length(&mut self) -> Result<usize, CodecError> {
        usize::try_from(read_uvarint(self.bytes, &mut self.offset)?)
            .map_err(|_| CodecError::InvalidValue)
    }
    fn count(&mut self, minimum_bytes: usize) -> Result<usize, CodecError> {
        let count = self.length()?;
        if count > (self.bytes.len() - self.offset) / minimum_bytes {
            return Err(CodecError::InvalidValue);
        }
        Ok(count)
    }
    fn string(&mut self) -> Result<&'a str, CodecError> {
        let length = self.length()?;
        std::str::from_utf8(self.take(length)?).map_err(|_| CodecError::InvalidValue)
    }
    fn value(&mut self) -> Result<(u8, &'a [u8]), CodecError> {
        let kind = self.take(1)?[0];
        let length = self.length()?;
        Ok((kind, self.take(length)?))
    }
    fn end(&self) -> Result<(), CodecError> {
        if self.offset == self.bytes.len() {
            Ok(())
        } else {
            Err(CodecError::InvalidValue)
        }
    }
}

fn canonical_payload(kind: u8, bytes: &[u8], depth: usize) -> Result<Vec<u8>, CodecError> {
    if depth > MAX_DEPTH {
        return Err(CodecError::InvalidValue);
    }
    match kind {
        NULL if !bytes.is_empty() => return Err(CodecError::InvalidValue),
        BOOL => {
            decode::<bool>(bytes, 0)?;
        }
        UINT => {
            decode::<u64>(bytes, 0)?;
        }
        SINT => {
            decode::<i64>(bytes, 0)?;
        }
        FLOAT64 => {
            decode::<f64>(bytes, 0)?;
        }
        STRING => {
            std::str::from_utf8(bytes).map_err(|_| CodecError::InvalidValue)?;
        }
        ARRAY => {
            let mut cursor = Cursor::new(bytes);
            let count = cursor.count(2)?;
            let mut output = Vec::with_capacity(bytes.len());
            write_uvarint(&mut output, count as u64);
            for _ in 0..count {
                let (kind, payload) = cursor.value()?;
                let canonical = canonical_payload(kind, payload, depth + 1)?;
                output.push(kind);
                write_uvarint(&mut output, canonical.len() as u64);
                output.extend_from_slice(&canonical);
            }
            cursor.end()?;
            return Ok(output);
        }
        MAP => {
            let mut cursor = Cursor::new(bytes);
            let count = cursor.count(3)?;
            let mut entries = Vec::with_capacity(count);
            for _ in 0..count {
                let key = cursor.string()?;
                let (kind, payload) = cursor.value()?;
                entries.push((key, kind, payload));
            }
            cursor.end()?;
            entries.sort_unstable_by_key(|entry| entry.0);
            let mut output = Vec::with_capacity(bytes.len());
            write_uvarint(&mut output, count as u64);
            let mut previous = None;
            for (key, kind, payload) in entries {
                if previous == Some(key) {
                    return Err(CodecError::InvalidValue);
                }
                previous = Some(key);
                let canonical = canonical_payload(kind, payload, depth + 1)?;
                write_uvarint(&mut output, key.len() as u64);
                output.extend_from_slice(key.as_bytes());
                output.push(kind);
                write_uvarint(&mut output, canonical.len() as u64);
                output.extend_from_slice(&canonical);
            }
            return Ok(output);
        }
        _ => {}
    }
    Ok(bytes.to_vec())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn scalar_constructors_and_public_adapter() {
        let json = serde_json::json!({"empty": null, "bool": true, "uint": u64::MAX, "sint": i64::MIN, "float": 1.5, "text": "中文", "array": [true, {"x": 1}]});
        let map = Extensions::from_json_object(&json).unwrap();
        assert_eq!(map.to_json(), json);
        assert_eq!(
            decode::<Extensions>(&encode(&map, 0).unwrap(), 0).unwrap(),
            map
        );
        let bytes = ExtensionValue::bytes(vec![0, 255]);
        assert_eq!(
            bytes.to_json()["$id_tlv"]["payload"],
            serde_json::json!([0, 255])
        );
        let future = ExtensionValue::from_raw(200, &[1, 2, 3]).unwrap();
        assert_eq!(
            decode::<ExtensionValue>(&encode(&future, 0).unwrap(), 0).unwrap(),
            future
        );
        assert_eq!(
            ExtensionValue::float64(f64::NAN).to_json()["$id_tlv"]["kind"],
            FLOAT64
        );
    }

    #[test]
    fn unordered_nested_maps_canonicalize_and_duplicates_fail() {
        let raw = [2, 1, b'z', UINT, 1, 1, 1, b'a', STRING, 1, b'x'];
        let value = ExtensionValue::from_raw(MAP, &raw).unwrap();
        assert_eq!(
            value.payload(),
            [2, 1, b'a', STRING, 1, b'x', 1, b'z', UINT, 1, 1]
        );
        assert!(ExtensionValue::from_raw(MAP, &[2, 1, b'a', NULL, 0, 1, b'a', NULL, 0]).is_err());
        assert!(Extensions::read_value(&[2, 1, b'a', NULL, 0, 1, b'a', NULL, 0], 0).is_err());
    }

    #[test]
    fn malformed_known_values_and_deep_input_fail() {
        for (kind, payload) in [
            (NULL, &[1][..]),
            (BOOL, &[2][..]),
            (UINT, &[0x80, 0][..]),
            (SINT, &[0, 0][..]),
            (STRING, &[0xed, 0xa0, 0x80][..]),
            (FLOAT64, &[0][..]),
            (ARRAY, &[2, NULL, 0][..]),
            (MAP, &[1, 2, b'a'][..]),
        ] {
            assert!(ExtensionValue::from_raw(kind, payload).is_err());
        }
        let mut payload = vec![];
        let mut kind = NULL;
        for _ in 0..66 {
            let mut next = vec![1, kind];
            write_uvarint(&mut next, payload.len() as u64);
            next.extend_from_slice(&payload);
            payload = next;
            kind = ARRAY;
        }
        assert!(ExtensionValue::from_raw(kind, &payload).is_err());
    }
}
