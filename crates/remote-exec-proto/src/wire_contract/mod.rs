//! Contract types for the v2 broker/daemon protocol.
//!
//! This module is the source for the generated C++ types and codecs. Keep it
//! to the shapes the generator supports: named structs, unit enums, `String`,
//! integers, `bool`, `Vec<T>`, `Option<T>`, and named types from this module.

use schemars::JsonSchema;
use serde::{Deserialize, Deserializer, Serialize, Serializer};

mod exec;
mod fetch;
mod forward;
mod transcript;
mod transfer;

pub use exec::{
    ExecOutputResponse, ExecPtySize, ExecResponseEnvelope, ExecStartRequest, ExecWarning,
    ExecWriteRequest,
};
pub use fetch::{FetchRequest, FetchResponse};
pub use forward::{
    DatagramHeader, ForwardAccept, ForwardDial, ForwardProtocol, ForwardRegister,
    ForwardRegisterAck, ForwardRemove, ForwardRemoveAck, ForwardRole,
};
pub use transcript::{
    ExecAck, ExecAttach, GapInfo, GapReason, ReplayInfo, TerminalReason, TranscriptAck,
    TranscriptAppendHeader, TranscriptClose, TranscriptOpen, TranscriptOpenResult, TranscriptRead,
    TranscriptReadResult, TranscriptStatus, TranscriptTrim,
};
pub use transfer::{
    DestinationState, EntryEnd, EntryKind, EntryStart, ExportOpen, ImportOpen, Root, RootKind,
    RootStart, Roots, TransferAccept, TransferComplete, TransferCompression, TransferMode,
    TransferOverwrite, TransferSymlinkMode, TransferWarning,
};

mod hex_id {
    use serde::{Deserialize, Deserializer, Serializer};

    pub fn serialize<S: Serializer>(bytes: &[u8; 16], serializer: S) -> Result<S::Ok, S::Error> {
        serializer.serialize_str(&encode(bytes))
    }

    pub fn deserialize<'de, D: Deserializer<'de>>(deserializer: D) -> Result<[u8; 16], D::Error> {
        let text = String::deserialize(deserializer)?;
        decode(&text).map_err(serde::de::Error::custom)
    }

    fn encode(bytes: &[u8; 16]) -> String {
        const DIGITS: &[u8; 16] = b"0123456789abcdef";
        let mut text = String::with_capacity(32);
        for byte in bytes {
            text.push(DIGITS[(byte >> 4) as usize] as char);
            text.push(DIGITS[(byte & 0x0f) as usize] as char);
        }
        text
    }

    fn decode(text: &str) -> Result<[u8; 16], String> {
        if text.len() != 32 {
            return Err("identifier must be 32 hex characters".to_string());
        }
        let mut bytes = [0u8; 16];
        let raw = text.as_bytes();
        for index in 0..16 {
            let high = digit(raw[index * 2])?;
            let low = digit(raw[index * 2 + 1])?;
            bytes[index] = (high << 4) | low;
        }
        Ok(bytes)
    }

    fn digit(value: u8) -> Result<u8, String> {
        match value {
            b'0'..=b'9' => Ok(value - b'0'),
            b'a'..=b'f' => Ok(10 + value - b'a'),
            _ => Err("identifier must use lowercase hex".to_string()),
        }
    }
}

/// A target identifier.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord, JsonSchema)]
#[schemars(with = "String")]
pub struct TargetId(pub [u8; 16]);

impl Serialize for TargetId {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        hex_id::serialize(&self.0, serializer)
    }
}

impl<'de> Deserialize<'de> for TargetId {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        hex_id::deserialize(deserializer).map(Self)
    }
}

/// A per-process daemon instance identifier.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord, JsonSchema)]
#[schemars(with = "String")]
pub struct InstanceId(pub [u8; 16]);

impl Serialize for InstanceId {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        hex_id::serialize(&self.0, serializer)
    }
}

impl<'de> Deserialize<'de> for InstanceId {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        hex_id::deserialize(deserializer).map(Self)
    }
}

/// An opaque session or forward identifier.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord, JsonSchema)]
#[schemars(with = "String")]
pub struct ObjectId(pub [u8; 16]);

impl Serialize for ObjectId {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        hex_id::serialize(&self.0, serializer)
    }
}

impl<'de> Deserialize<'de> for ObjectId {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        hex_id::deserialize(deserializer).map(Self)
    }
}

/// A protocol error.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct Error {
    /// Error kind, for example `invalid_input`.
    pub kind: String,
    /// Stable wire code.
    pub code: String,
    /// Human-readable message.
    pub message: String,
    /// Structured detail for callers and logs.
    #[serde(default)]
    pub details: serde_json::Value,
    /// Whether a retry may succeed.
    pub retryable: bool,
    /// Optional retry delay hint.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub retry_after_ms: Option<u32>,
    /// Target selected by the caller.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub target: Option<String>,
    /// Daemon instance that produced the error, when known.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub instance_id: Option<String>,
    /// Operation name.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub operation: Option<String>,
    /// Request correlation id.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub request_id: Option<String>,
}

/// First message on a broker-daemon connection.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct Hello {
    /// Negotiated protocol version.
    pub protocol_version: u32,
    /// Stable broker identifier.
    pub broker_id: String,
    /// Capability names the broker supports.
    pub capabilities: Vec<String>,
}

/// Daemon response to `Hello`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct Welcome {
    /// Negotiated protocol version.
    pub protocol_version: u32,
    /// Stable daemon identifier.
    pub daemon_id: String,
    /// Per-process instance identifier.
    pub instance_id: InstanceId,
    /// Opaque identifier for this broker-daemon connection.
    pub connection_id: String,
    /// Capability names the daemon supports.
    pub capabilities: Vec<String>,
    /// Maximum concurrent sessions on this daemon.
    pub max_sessions: u32,
    /// Maximum concurrent forward streams on this daemon.
    pub max_forward_streams: u32,
    /// Maximum concurrent streams for one forward.
    pub max_streams_per_forward: u32,
    /// Maximum queued bytes for one forward stream.
    pub max_forward_queued_bytes: u64,
}

/// Control-stream ping or pong body.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ControlPing {
    /// Monotonic sequence used to match pongs.
    pub sequence: u64,
}

/// Output stream of an exec session.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum OutputStream {
    /// Standard output.
    Stdout,
    /// Standard error.
    Stderr,
}

/// One pushed output chunk.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecOutputChunk {
    /// Monotonic sequence number.
    pub seq: u64,
    /// Which stream produced the bytes.
    pub stream: OutputStream,
    /// Canonical text.
    pub text: String,
}

/// Terminal event for an exec session.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecExit {
    /// Exit code, or 0 when the process was signalled.
    pub code: i32,
    /// Signal number when the process was signalled.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub signal: Option<i32>,
    /// Wall-clock duration in milliseconds.
    pub wall_time_ms: u64,
}

/// Non-fatal warning attached to a response.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct Warning {
    /// Stable warning code.
    pub code: String,
    /// Human-readable message.
    pub message: String,
    /// Optional detail.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub detail: Option<String>,
}
