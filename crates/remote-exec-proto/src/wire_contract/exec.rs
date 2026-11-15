//! Exec request and response payloads exchanged over mux request streams.

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Copy, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct ExecPtySize {
    /// Terminal rows.
    pub rows: u16,
    /// Terminal columns.
    pub cols: u16,
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct ExecStartRequest {
    /// Shell command line.
    pub cmd: String,
    /// Working directory override.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub workdir: Option<String>,
    /// Shell override.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub shell: Option<String>,
    /// Whether to allocate a PTY.
    pub tty: bool,
    /// Initial wait in milliseconds.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub yield_time_ms: Option<u64>,
    /// Preview token cap for the legacy response window.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub max_output_tokens: Option<u32>,
    /// Whether to load login profiles.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub login: Option<bool>,
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct ExecWriteRequest {
    /// Daemon-local session identifier.
    pub daemon_session_id: String,
    /// Bytes to write to stdin.
    pub chars: String,
    /// Poll wait in milliseconds.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub yield_time_ms: Option<u64>,
    /// Preview token cap for the legacy response window.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub max_output_tokens: Option<u32>,
    /// Live TTY resize applied before writing or polling.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub pty_size: Option<ExecPtySize>,
}

/// Terminate a daemon-owned exec session and wait for its output stream to finish.
#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct ExecTerminateRequest {
    /// Daemon-local session identifier.
    pub daemon_session_id: String,
}

/// Acknowledgement that the process has exited and output capture has finished.
#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct ExecTerminateResponse {
    pub terminated: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct ExecWarning {
    /// Stable warning code.
    pub code: String,
    /// Human-readable message.
    pub message: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq)]
pub struct ExecOutputResponse {
    /// Daemon instance that owns the session.
    pub daemon_instance_id: String,
    /// Whether the process is still running.
    pub running: bool,
    /// Response correlation hint.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub chunk_id: Option<String>,
    /// Wall-clock duration in seconds.
    pub wall_time_seconds: f64,
    /// Exit code when the process has exited.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub exit_code: Option<i32>,
    /// Approximate token count of the produced output.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub original_token_count: Option<u32>,
    /// Output preview.
    pub output: String,
    /// Non-fatal warnings.
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub warnings: Vec<ExecWarning>,
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq)]
pub struct ExecResponseEnvelope {
    /// Daemon-local session identifier when the command is still running.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub daemon_session_id: Option<String>,
    /// Response fields.
    #[serde(flatten)]
    pub output: ExecOutputResponse,
}
