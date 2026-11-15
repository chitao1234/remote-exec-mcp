use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Copy, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum HealthStatus {
    Ok,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct HealthCheckResponse {
    pub status: HealthStatus,
    pub daemon_version: String,
    pub daemon_instance_id: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct DaemonIdentity {
    pub daemon_version: String,
    pub hostname: String,
    pub platform: String,
    pub arch: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, JsonSchema, PartialEq, Eq)]
pub struct TargetCapabilities {
    pub supports_exec: bool,
    pub supports_apply_patch: bool,
    pub supports_pty: bool,
    pub supports_port_forward: bool,
    #[serde(default)]
    pub supports_file_tools: bool,
}

impl TargetCapabilities {
    pub fn supports_compatible_port_forward(&self) -> bool {
        self.supports_port_forward
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct TargetInfoResponse {
    pub exec_yield_policy: crate::wire_contract::ExecYieldPolicy,
    pub target: String,
    /// Stable daemon principal.
    #[serde(default)]
    pub daemon_id: String,
    pub daemon_instance_id: String,
    #[serde(flatten)]
    pub identity: DaemonIdentity,
    #[serde(flatten)]
    pub capabilities: TargetCapabilities,
    pub supports_image_read: bool,
    #[serde(default)]
    pub supports_transfer_compression: bool,
}

#[cfg(test)]
mod tests {
    use super::TargetCapabilities;

    fn capabilities(supports_port_forward: bool) -> TargetCapabilities {
        TargetCapabilities {
            supports_exec: true,
            supports_apply_patch: true,
            supports_pty: true,
            supports_port_forward,
            supports_file_tools: true,
        }
    }

    #[test]
    fn compatible_port_forward_support_tracks_the_capability_flag() {
        assert!(capabilities(true).supports_compatible_port_forward());
        assert!(!capabilities(false).supports_compatible_port_forward());
    }
}
