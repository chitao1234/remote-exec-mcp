use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::rpc::{DaemonIdentity, ExecPtySize, ExecWarning, TargetCapabilities};

#[derive(Debug, Clone, Deserialize, Serialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct ExecCommandInput {
    pub target: String,
    pub cmd: String,
    #[serde(default)]
    pub workdir: Option<String>,
    #[serde(default)]
    pub shell: Option<String>,
    #[serde(default)]
    pub tty: bool,
    #[serde(default)]
    pub yield_time_ms: Option<u64>,
    #[serde(default)]
    pub max_output_tokens: Option<u32>,
    #[serde(default)]
    pub login: Option<bool>,
}

#[derive(Debug, Clone, Default, Deserialize, Serialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct ListTargetsInput {}

#[derive(Debug, Clone, Deserialize, Serialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct WriteStdinInput {
    pub session_id: String,
    /// PTY input text. Without a PTY, an exact Ctrl+C, Ctrl-C, ^C, or U+0003
    /// interrupts the command. Text spellings are ASCII case-insensitive.
    #[serde(default)]
    pub chars: Option<String>,
    /// Milliseconds to wait before returning output while the session is running.
    /// The target's configured minimum and maximum apply. Exit or failure can return sooner.
    #[serde(default)]
    pub yield_time_ms: Option<u64>,
    #[serde(default)]
    pub max_output_tokens: Option<u32>,
    #[serde(default)]
    pub pty_size: Option<ExecPtySize>,
    #[serde(default)]
    pub target: Option<String>,
}

#[derive(Debug, Clone, Serialize, JsonSchema)]
pub struct CommandToolResult {
    pub target: String,
    pub chunk_id: Option<String>,
    pub wall_time_seconds: f64,
    pub exit_code: Option<i32>,
    pub session_id: Option<String>,
    pub original_token_count: Option<u32>,
    pub output: String,
    /// Session status at fetch time: `running`, `exited`, or `lost`.
    pub status: String,
    /// Failure that prevented complete command output or its result from being delivered.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub error: Option<crate::error::Error>,
    /// Agent-readable transcript path on the local endpoint, when archived.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub output_path: Option<String>,
    /// Logical offset the next fetch starts from.
    pub next_offset: u64,
    /// Total bytes produced by the session.
    pub total_bytes: u64,
    /// Whether the served window intersects a dropped range.
    pub gap: bool,
    /// Oldest retained logical offset when `gap` is true.
    pub earliest_offset: u64,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub warnings: Vec<ExecWarning>,
}

#[derive(Debug, Clone, Serialize, JsonSchema)]
pub struct ListTargetDaemonInfo {
    #[serde(flatten)]
    pub identity: DaemonIdentity,
    pub supports_exec: bool,
    pub supports_apply_patch: bool,
    pub supports_pty: bool,
    pub supports_port_forward: bool,
    pub supports_file_tools: bool,
    pub supports_image_read: bool,
    pub supports_transfer: bool,
}

impl ListTargetDaemonInfo {
    pub fn from_identity_and_capabilities(
        identity: DaemonIdentity,
        capabilities: &TargetCapabilities,
        supports_image_read: bool,
    ) -> Self {
        Self {
            identity,
            supports_exec: capabilities.supports_exec,
            supports_apply_patch: capabilities.supports_apply_patch,
            supports_pty: capabilities.supports_pty,
            supports_port_forward: capabilities.supports_compatible_port_forward(),
            supports_file_tools: capabilities.supports_file_tools,
            supports_image_read,
            supports_transfer: capabilities.supports_compatible_transfer(),
        }
    }
}

#[derive(Debug, Clone, Serialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum TargetHealthStatus {
    Unknown,
    Healthy,
    MaybeUnhealthy,
    Unhealthy,
}

#[derive(Debug, Clone, Serialize, JsonSchema)]
pub struct ListTargetEntry {
    pub name: String,
    pub healthy: bool,
    pub health_status: TargetHealthStatus,
    pub daemon_info: Option<ListTargetDaemonInfo>,
}

#[derive(Debug, Clone, Serialize, JsonSchema)]
pub struct ListTargetsResult {
    pub targets: Vec<ListTargetEntry>,
}
