//! Contract types for the v2 broker/daemon protocol.
//!
//! This module is the source for the generated C++ types and codecs. Keep it
//! to the shapes the generator supports: named structs, unit enums, `String`,
//! integers, `bool`, `Vec<T>`, `Option<T>`, and named types from this module.

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

/// A protocol error.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct Error {
    /// Error kind, for example `invalid_input`.
    pub kind: String,
    /// Stable wire code.
    pub code: String,
    /// Human-readable message.
    pub message: String,
    /// Whether a retry may succeed.
    pub retryable: bool,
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
    pub instance_id: String,
    /// Capability names the daemon supports.
    pub capabilities: Vec<String>,
    /// Maximum concurrent sessions on this daemon.
    pub max_sessions: u32,
    /// Maximum concurrent forward streams on this daemon.
    pub max_forward_streams: u32,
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
    pub detail: Option<String>,
}
