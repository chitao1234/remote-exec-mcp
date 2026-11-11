use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::rpc::{
    DaemonIdentity, ExecPtySize, ExecWarning, FileToolProtocolVersion, TargetCapabilities,
    TransferStreamProtocolVersion,
};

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
    #[serde(default)]
    pub chars: Option<String>,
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
    pub session_command: Option<String>,
    pub original_token_count: Option<u32>,
    pub output: String,
    /// Session status at fetch time: `running`, `exited`, or `lost`.
    pub status: String,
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
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub transfer_stream_protocol_version: Option<TransferStreamProtocolVersion>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub file_tool_protocol_version: Option<FileToolProtocolVersion>,
}

impl ListTargetDaemonInfo {
    pub fn from_identity_and_capabilities(
        identity: DaemonIdentity,
        capabilities: &TargetCapabilities,
    ) -> Self {
        Self {
            identity,
            supports_exec: capabilities.supports_exec,
            supports_apply_patch: capabilities.supports_apply_patch,
            supports_pty: capabilities.supports_pty,
            supports_port_forward: capabilities.supports_compatible_port_forward(),
            transfer_stream_protocol_version: capabilities.transfer_stream_protocol_version,
            file_tool_protocol_version: capabilities.file_tool_protocol_version,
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
