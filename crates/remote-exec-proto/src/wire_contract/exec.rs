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
    /// Live TTY resize applied before writing, including resize-only controls.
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

/// Control acknowledgement. Output and completion are delivered by exec attach.
#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct ExecControlResponse {
    pub daemon_session_id: String,
    pub daemon_instance_id: String,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub warnings: Vec<ExecWarning>,
}

/// Broker wait policy advertised by the target.
#[derive(Debug, Clone, Copy, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct ExecYieldTime {
    pub default_ms: u64,
    pub min_ms: u64,
    pub max_ms: u64,
}

impl ExecYieldTime {
    pub fn resolve_ms(self, requested: Option<u64>) -> u64 {
        requested
            .unwrap_or(self.default_ms)
            .clamp(self.min_ms, self.max_ms)
    }
}

#[derive(Debug, Clone, Copy, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct ExecYieldPolicy {
    pub exec_command: ExecYieldTime,
    pub write_stdin_poll: ExecYieldTime,
    pub write_stdin_input: ExecYieldTime,
}
