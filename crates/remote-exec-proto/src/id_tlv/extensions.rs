//! Open string-key error details encoded directly as ID-TLV values.

use std::collections::BTreeMap;

use super::value::{CodecError, Value, decode, initial_capacity, varint_len};
use super::{read_uvarint, write_uvarint};

pub use crate::generated::contract::extension_kind::{
    ARRAY, BOOL, BYTES, FLOAT64, MAP, NULL, SINT, STRING, UINT,
};
const MAX_DEPTH: usize = 64;

/// A typed extension value. Unknown future kinds retain their original bytes.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ExtensionValue {
    Null,
    Bool(bool),
    Uint(u64),
    Sint(i64),
    Float64(u64),
    String(String),
    Bytes(Vec<u8>),
    Array(Vec<ExtensionValue>),
    Map(Extensions),
    Opaque { kind: u8, payload: Vec<u8> },
}

impl Default for ExtensionValue {
    fn default() -> Self {
        Self::Null
    }
}

impl ExtensionValue {
    pub fn from_raw(kind: u8, payload: &[u8]) -> Result<Self, CodecError> {
        Self::from_raw_at(kind, payload, 0)
    }

    fn from_raw_at(kind: u8, payload: &[u8], depth: usize) -> Result<Self, CodecError> {
        if depth > MAX_DEPTH {
            return Err(CodecError::InvalidValue);
        }
        Ok(match kind {
            NULL if payload.is_empty() => Self::Null,
            NULL => return Err(CodecError::InvalidValue),
            BOOL => Self::Bool(decode(payload, 0)?),
            UINT => Self::Uint(decode(payload, 0)?),
            SINT => Self::Sint(decode(payload, 0)?),
            FLOAT64 => Self::Float64(decode::<f64>(payload, 0)?.to_bits()),
            STRING => Self::String(
                std::str::from_utf8(payload)
                    .map_err(|_| CodecError::InvalidValue)?
                    .to_owned(),
            ),
            BYTES => Self::Bytes(payload.to_vec()),
            ARRAY => {
                let mut cursor = Cursor::new(payload);
                let count = cursor.count(2)?;
                let mut values = Vec::with_capacity(initial_capacity::<Self>(count));
                for _ in 0..count {
                    let (kind, raw) = cursor.value()?;
                    values.push(Self::from_raw_at(kind, raw, depth + 1)?);
                }
                cursor.end()?;
                Self::Array(values)
            }
            MAP => {
                let mut cursor = Cursor::new(payload);
                let count = cursor.count(3)?;
                let mut values = Extensions::new();
                for _ in 0..count {
                    let key = cursor.string()?.to_owned();
                    let (kind, raw) = cursor.value()?;
                    let value = Self::from_raw_at(kind, raw, depth + 1)?;
                    if values.insert(key, value).is_some() {
                        return Err(CodecError::InvalidValue);
                    }
                }
                cursor.end()?;
                Self::Map(values)
            }
            _ => Self::Opaque {
                kind,
                payload: payload.to_vec(),
            },
        })
    }

    pub fn null() -> Self {
        Self::Null
    }

    pub fn boolean(value: bool) -> Self {
        Self::Bool(value)
    }

    pub fn uint(value: u64) -> Self {
        Self::Uint(value)
    }

    pub fn sint(value: i64) -> Self {
        Self::Sint(value)
    }

    pub fn float64(value: f64) -> Self {
        Self::Float64(value.to_bits())
    }

    pub fn string(value: impl Into<String>) -> Self {
        Self::String(value.into())
    }

    pub fn bytes(value: impl Into<Vec<u8>>) -> Self {
        Self::Bytes(value.into())
    }

    pub fn array(values: &[Self]) -> Result<Self, CodecError> {
        let value = Self::Array(values.to_vec());
        value.validate_depth(0)?;
        Ok(value)
    }

    pub fn map(values: &Extensions) -> Result<Self, CodecError> {
        let value = Self::Map(values.clone());
        value.validate_depth(0)?;
        Ok(value)
    }

    pub fn kind(&self) -> u8 {
        match self {
            Self::Null => NULL,
            Self::Bool(_) => BOOL,
            Self::Uint(_) => UINT,
            Self::Sint(_) => SINT,
            Self::Float64(_) => FLOAT64,
            Self::String(_) => STRING,
            Self::Bytes(_) => BYTES,
            Self::Array(_) => ARRAY,
            Self::Map(_) => MAP,
            Self::Opaque { kind, .. } => *kind,
        }
    }

    pub fn as_bool(&self) -> Option<bool> {
        match self {
            Self::Bool(value) => Some(*value),
            _ => None,
        }
    }

    pub fn as_uint(&self) -> Option<u64> {
        match self {
            Self::Uint(value) => Some(*value),
            _ => None,
        }
    }

    pub fn as_sint(&self) -> Option<i64> {
        match self {
            Self::Sint(value) => Some(*value),
            _ => None,
        }
    }

    pub fn as_float64(&self) -> Option<f64> {
        match self {
            Self::Float64(bits) => Some(f64::from_bits(*bits)),
            _ => None,
        }
    }

    pub fn as_str(&self) -> Option<&str> {
        match self {
            Self::String(value) => Some(value),
            _ => None,
        }
    }

    pub fn as_bytes(&self) -> Option<&[u8]> {
        match self {
            Self::Bytes(value) => Some(value),
            _ => None,
        }
    }

    pub fn as_array(&self) -> Option<&[Self]> {
        match self {
            Self::Array(values) => Some(values),
            _ => None,
        }
    }

    /// Explicit MCP/diagnostic projection. The wire codec does not call this.
    pub fn to_mcp_json(&self) -> serde_json::Value {
        use serde_json::Value as Json;
        match self {
            Self::Null => Json::Null,
            Self::Bool(value) => Json::Bool(*value),
            Self::Uint(value) => Json::from(*value),
            Self::Sint(value) => Json::from(*value),
            Self::Float64(bits) => {
                let value = f64::from_bits(*bits);
                serde_json::Number::from_f64(value)
                    .map(Json::Number)
                    .unwrap_or_else(|| self.tagged_mcp_json())
            }
            Self::String(value) => Json::from(value.clone()),
            Self::Bytes(_) | Self::Opaque { .. } => self.tagged_mcp_json(),
            Self::Array(values) => Json::Array(values.iter().map(Self::to_mcp_json).collect()),
            Self::Map(values) => values.to_mcp_json(),
        }
    }

    fn tagged_mcp_json(&self) -> serde_json::Value {
        serde_json::json!({
            "$id_tlv": {
                "kind": self.kind(),
                "payload": self.encoded_payload(),
            }
        })
    }

    fn payload_len(&self) -> usize {
        match self {
            Self::Null => 0,
            Self::Bool(value) => value.value_len(0),
            Self::Uint(value) => value.value_len(0),
            Self::Sint(value) => value.value_len(0),
            Self::Float64(bits) => f64::from_bits(*bits).value_len(0),
            Self::String(value) => value.len(),
            Self::Bytes(value) => value.len(),
            Self::Array(values) => {
                varint_len(values.len() as u64)
                    + values.iter().map(|value| value.value_len(0)).sum::<usize>()
            }
            Self::Map(values) => values.value_len(0),
            Self::Opaque { payload, .. } => payload.len(),
        }
    }

    fn write_payload(&self, output: &mut Vec<u8>) {
        match self {
            Self::Null => {}
            Self::Bool(value) => value.write_value(output, 0),
            Self::Uint(value) => value.write_value(output, 0),
            Self::Sint(value) => value.write_value(output, 0),
            Self::Float64(bits) => f64::from_bits(*bits).write_value(output, 0),
            Self::String(value) => output.extend_from_slice(value.as_bytes()),
            Self::Bytes(value) => output.extend_from_slice(value),
            Self::Array(values) => {
                write_uvarint(output, values.len() as u64);
                for value in values {
                    value.write_value(output, 0);
                }
            }
            Self::Map(values) => values.write_value(output, 0),
            Self::Opaque { payload, .. } => output.extend_from_slice(payload),
        }
    }

    fn encoded_payload(&self) -> Vec<u8> {
        let mut payload = Vec::with_capacity(self.payload_len());
        self.write_payload(&mut payload);
        payload
    }

    fn validate_depth(&self, depth: usize) -> Result<(), CodecError> {
        if depth > MAX_DEPTH {
            return Err(CodecError::InvalidValue);
        }
        match self {
            Self::Array(values) => {
                for value in values {
                    value.validate_depth(depth + 1)?;
                }
            }
            Self::Map(values) => {
                for (_, value) in values.iter() {
                    value.validate_depth(depth + 1)?;
                }
            }
            _ => {}
        }
        Ok(())
    }
}

impl Value for ExtensionValue {
    fn value_len(&self, _minor: u16) -> usize {
        let payload_len = self.payload_len();
        1 + varint_len(payload_len as u64) + payload_len
    }

    fn write_value(&self, output: &mut Vec<u8>, _minor: u16) {
        let payload_len = self.payload_len();
        output.push(self.kind());
        write_uvarint(output, payload_len as u64);
        self.write_payload(output);
    }

    fn read_value(bytes: &[u8], _minor: u16) -> Result<Self, CodecError> {
        let mut cursor = Cursor::new(bytes);
        let (kind, payload) = cursor.value()?;
        cursor.end()?;
        Self::from_raw(kind, payload)
    }
}

/// Sorted open-name error details.
#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct Extensions(BTreeMap<String, ExtensionValue>);

impl serde::Serialize for Extensions {
    fn serialize<S: serde::Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        use serde::ser::SerializeMap;

        let mut map = serializer.serialize_map(Some(self.0.len()))?;
        for (key, value) in &self.0 {
            map.serialize_entry(key, value)?;
        }
        map.end()
    }
}

impl<'de> serde::Deserialize<'de> for Extensions {
    fn deserialize<D: serde::Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct ExtensionsVisitor;

        impl<'de> serde::de::Visitor<'de> for ExtensionsVisitor {
            type Value = Extensions;

            fn expecting(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
                formatter.write_str("an extension map or null")
            }

            fn visit_unit<E: serde::de::Error>(self) -> Result<Self::Value, E> {
                Ok(Extensions::new())
            }

            fn visit_none<E: serde::de::Error>(self) -> Result<Self::Value, E> {
                Ok(Extensions::new())
            }

            fn visit_map<A: serde::de::MapAccess<'de>>(
                self,
                mut access: A,
            ) -> Result<Self::Value, A::Error> {
                let mut values = Extensions::new();
                while let Some((key, value)) = access.next_entry::<String, ExtensionValue>()? {
                    values.insert(key, value);
                }
                Ok(values)
            }
        }

        deserializer.deserialize_any(ExtensionsVisitor)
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

    /// Explicit MCP/diagnostic projection.
    pub fn to_mcp_json(&self) -> serde_json::Value {
        serde_json::Value::Object(
            self.0
                .iter()
                .map(|(key, value)| (key.clone(), value.to_mcp_json()))
                .collect(),
        )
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
            let key = cursor.string()?.to_owned();
            let (kind, raw) = cursor.value()?;
            if values
                .insert(key, ExtensionValue::from_raw(kind, raw)?)
                .is_some()
            {
                return Err(CodecError::InvalidValue);
            }
        }
        cursor.end()?;
        Ok(values)
    }
}

impl serde::Serialize for ExtensionValue {
    fn serialize<S: serde::Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        use serde::ser::SerializeSeq;

        match self {
            Self::Null => serializer.serialize_unit(),
            Self::Bool(value) => serializer.serialize_bool(*value),
            Self::Uint(value) => serializer.serialize_u64(*value),
            Self::Sint(value) => serializer.serialize_i64(*value),
            Self::Float64(bits) => {
                let value = f64::from_bits(*bits);
                if value.is_finite() {
                    serializer.serialize_f64(value)
                } else {
                    serialize_tagged(self, serializer)
                }
            }
            Self::String(value) => serializer.serialize_str(value),
            Self::Bytes(_) | Self::Opaque { .. } => serialize_tagged(self, serializer),
            Self::Array(values) => {
                let mut sequence = serializer.serialize_seq(Some(values.len()))?;
                for value in values {
                    sequence.serialize_element(value)?;
                }
                sequence.end()
            }
            Self::Map(values) => values.serialize(serializer),
        }
    }
}

fn serialize_tagged<S: serde::Serializer>(
    value: &ExtensionValue,
    serializer: S,
) -> Result<S::Ok, S::Error> {
    use serde::ser::SerializeMap;

    #[derive(serde::Serialize)]
    struct TaggedPayload {
        kind: u8,
        payload: Vec<u8>,
    }

    let mut map = serializer.serialize_map(Some(1))?;
    map.serialize_entry(
        "$id_tlv",
        &TaggedPayload {
            kind: value.kind(),
            payload: value.encoded_payload(),
        },
    )?;
    map.end()
}

impl<'de> serde::Deserialize<'de> for ExtensionValue {
    fn deserialize<D: serde::Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        struct ExtensionValueVisitor;

        impl<'de> serde::de::Visitor<'de> for ExtensionValueVisitor {
            type Value = ExtensionValue;

            fn expecting(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
                formatter.write_str("an extension value")
            }

            fn visit_unit<E: serde::de::Error>(self) -> Result<Self::Value, E> {
                Ok(ExtensionValue::Null)
            }

            fn visit_bool<E: serde::de::Error>(self, value: bool) -> Result<Self::Value, E> {
                Ok(ExtensionValue::Bool(value))
            }

            fn visit_u64<E: serde::de::Error>(self, value: u64) -> Result<Self::Value, E> {
                Ok(ExtensionValue::Uint(value))
            }

            fn visit_i64<E: serde::de::Error>(self, value: i64) -> Result<Self::Value, E> {
                if value >= 0 {
                    Ok(ExtensionValue::Uint(value as u64))
                } else {
                    Ok(ExtensionValue::Sint(value))
                }
            }

            fn visit_f64<E: serde::de::Error>(self, value: f64) -> Result<Self::Value, E> {
                Ok(ExtensionValue::float64(value))
            }

            fn visit_str<E: serde::de::Error>(self, value: &str) -> Result<Self::Value, E> {
                Ok(ExtensionValue::String(value.to_owned()))
            }

            fn visit_string<E: serde::de::Error>(self, value: String) -> Result<Self::Value, E> {
                Ok(ExtensionValue::String(value))
            }

            fn visit_seq<A: serde::de::SeqAccess<'de>>(
                self,
                mut access: A,
            ) -> Result<Self::Value, A::Error> {
                let mut values = Vec::new();
                while let Some(value) = access.next_element()? {
                    values.push(value);
                }
                let value = ExtensionValue::Array(values);
                value.validate_depth(0).map_err(serde::de::Error::custom)?;
                Ok(value)
            }

            fn visit_map<A: serde::de::MapAccess<'de>>(
                self,
                mut access: A,
            ) -> Result<Self::Value, A::Error> {
                let mut values = Extensions::new();
                while let Some((key, value)) = access.next_entry::<String, ExtensionValue>()? {
                    values.insert(key, value);
                }
                let value = ExtensionValue::Map(values);
                value.validate_depth(0).map_err(serde::de::Error::custom)?;
                Ok(value)
            }
        }

        deserializer.deserialize_any(ExtensionValueVisitor)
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

#[cfg(test)]
mod tests {
    use super::super::value::encode;
    use super::*;

    #[test]
    fn typed_values_round_trip_through_id_tlv() {
        let mut nested = Extensions::new();
        nested.insert("x", ExtensionValue::uint(1));
        let mut map = Extensions::new();
        map.insert("empty", ExtensionValue::null());
        map.insert("bool", ExtensionValue::boolean(true));
        map.insert("uint", ExtensionValue::uint(u64::MAX));
        map.insert("sint", ExtensionValue::sint(i64::MIN));
        map.insert("float", ExtensionValue::float64(1.5));
        map.insert("text", ExtensionValue::string("中文"));
        map.insert("bytes", ExtensionValue::bytes(vec![0, 255]));
        map.insert(
            "array",
            ExtensionValue::array(&[ExtensionValue::boolean(true)]).unwrap(),
        );
        map.insert("map", ExtensionValue::map(&nested).unwrap());

        let bytes = encode(&map, 0).unwrap();
        assert_eq!(decode::<Extensions>(&bytes, 0).unwrap(), map);
        assert_eq!(
            ExtensionValue::bytes(vec![0, 255]).to_mcp_json(),
            serde_json::json!({"$id_tlv": {"kind": BYTES, "payload": [0, 255]}})
        );
    }

    #[test]
    fn unknown_kinds_and_non_finite_floats_have_stable_mcp_projection() {
        let future = ExtensionValue::from_raw(200, &[1, 2, 3]).unwrap();
        assert_eq!(
            decode::<ExtensionValue>(&encode(&future, 0).unwrap(), 0).unwrap(),
            future
        );
        assert_eq!(
            future.to_mcp_json(),
            serde_json::json!({"$id_tlv": {"kind": 200, "payload": [1, 2, 3]}})
        );
        assert_eq!(
            ExtensionValue::float64(f64::NAN).to_mcp_json()["$id_tlv"]["kind"],
            FLOAT64
        );
    }

    #[test]
    fn json_fixture_adapter_round_trips_nested_values() {
        let json = serde_json::json!({
            "array": [true, {"value": 17}],
            "null": null,
            "text": "中文",
        });
        let decoded: Extensions = serde_json::from_value(json.clone()).unwrap();
        assert_eq!(serde_json::to_value(&decoded).unwrap(), json);
    }

    #[test]
    fn maps_are_sorted_and_duplicate_keys_fail() {
        let raw = [2, 1, b'z', UINT, 1, 1, 1, b'a', STRING, 1, b'x'];
        let value = ExtensionValue::from_raw(MAP, &raw).unwrap();
        assert_eq!(
            encode(&value, 0).unwrap(),
            [MAP, 11, 2, 1, b'a', STRING, 1, b'x', 1, b'z', UINT, 1, 1]
        );
        assert!(ExtensionValue::from_raw(MAP, &[2, 1, b'a', NULL, 0, 1, b'a', NULL, 0]).is_err());
        assert!(Extensions::read_value(&[2, 1, b'a', NULL, 0, 1, b'a', NULL, 0], 0).is_err());
    }

    #[test]
    fn malformed_values_and_deep_input_fail() {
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
