use serde::{Deserialize, Serialize};

use remote_exec_proto::public::ForwardPortEntry;
use remote_exec_proto::rpc::TargetCapabilities;

pub const CUSTOM_METHOD: &str = "remote-exec/admin";
pub const PASSWORD_ENV: &str = "REMOTE_EXEC_ADMIN_PASSWORD";

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(tag = "operation", rename_all = "snake_case", deny_unknown_fields)]
pub enum AdminCommand {
    Status,
    TargetsList,
    TargetsShow { target: String },
    TargetsReconnect { target: String },
    TargetsEvict { target: String },
    SessionsList { target: Option<String> },
    SessionsShow { session_id: String },
    SessionsStop { session_id: String },
    ForwardsList,
    ForwardsClose { forward_ids: Vec<String> },
}

impl AdminCommand {
    pub(crate) fn requires_password(&self) -> bool {
        matches!(
            self,
            Self::TargetsReconnect { .. } | Self::TargetsEvict { .. }
        )
    }
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub struct AdminRequest {
    pub command: AdminCommand,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub password: Option<String>,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(tag = "result", content = "value", rename_all = "snake_case")]
pub enum AdminResponse {
    Status(AdminStatus),
    Targets(Vec<AdminTarget>),
    Target(AdminTarget),
    TargetAction(AdminTargetActionResult),
    Sessions(Vec<AdminSession>),
    Session(AdminSession),
    Stop(AdminStopResult),
    Forwards(Vec<ForwardPortEntry>),
    ForwardClose(Vec<ForwardPortEntry>),
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub struct AdminTarget {
    pub name: String,
    pub kind: AdminTargetKind,
    pub transport: Option<AdminTargetTransport>,
    pub connected: bool,
    pub health: AdminTargetHealth,
    pub daemon: Option<AdminDaemon>,
    pub disconnected_for_seconds: Option<u64>,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum AdminTargetTransport {
    Tls,
    Plaintext,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum AdminTargetKind {
    Configured,
    Dynamic,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum AdminTargetHealth {
    Unknown,
    Healthy,
    MaybeUnhealthy,
    Unhealthy,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub struct AdminDaemon {
    pub daemon_id: String,
    pub daemon_instance_id: String,
    pub daemon_version: String,
    pub hostname: String,
    pub platform: String,
    pub arch: String,
    pub capabilities: TargetCapabilities,
    pub supports_image_read: bool,
    pub supports_transcript_sink: bool,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub struct AdminTargetActionResult {
    pub target: String,
    pub action: AdminTargetAction,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum AdminTargetAction {
    ReconnectStarted,
    AlreadyDisconnected,
    Evicted,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub struct AdminStatus {
    pub broker_id: String,
    pub version: String,
    pub uptime_seconds: u64,
    pub configured_targets: usize,
    pub connected_targets: usize,
    pub sessions: usize,
    pub forwards: usize,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum AdminSessionState {
    ActiveOrUnconfirmed,
    Stopping,
    Exited,
    Lost,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub struct AdminSession {
    pub session_id: String,
    pub target: String,
    pub daemon_id: String,
    pub state: AdminSessionState,
    pub captured_through: u64,
    pub delivered_through: u64,
    pub exit_code: Option<i32>,
    pub close_cause: Option<remote_exec_proto::wire_contract::ExecCloseCause>,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum AdminStopStatus {
    Accepted,
    AlreadyStopping,
    AlreadyFinished,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub struct AdminStopResult {
    pub session_id: String,
    pub status: AdminStopStatus,
}

#[cfg(test)]
mod tests {
    use super::{AdminCommand, AdminRequest, AdminResponse};

    #[test]
    fn new_management_commands_round_trip_without_affecting_existing_status() {
        for command in [
            AdminCommand::TargetsList,
            AdminCommand::TargetsShow {
                target: "builder".into(),
            },
            AdminCommand::TargetsReconnect {
                target: "builder".into(),
            },
            AdminCommand::TargetsEvict {
                target: "builder".into(),
            },
            AdminCommand::ForwardsList,
            AdminCommand::ForwardsClose {
                forward_ids: vec!["fwd_abc".into()],
            },
        ] {
            let request = AdminRequest {
                command,
                password: None,
            };
            let value = serde_json::to_value(&request).unwrap();
            let decoded: AdminRequest = serde_json::from_value(value).unwrap();
            assert_eq!(
                serde_json::to_value(request).unwrap(),
                serde_json::to_value(decoded).unwrap()
            );
        }
        let status = AdminResponse::Status(super::AdminStatus {
            broker_id: "broker".into(),
            version: "test".into(),
            uptime_seconds: 1,
            configured_targets: 1,
            connected_targets: 1,
            sessions: 0,
            forwards: 0,
        });
        assert!(serde_json::to_value(status).unwrap()["result"] == "status");
    }

    #[test]
    fn only_connection_lifecycle_operations_require_passwords() {
        assert!(!AdminCommand::Status.requires_password());
        assert!(!AdminCommand::TargetsList.requires_password());
        assert!(
            !AdminCommand::TargetsShow {
                target: "builder".into()
            }
            .requires_password()
        );
        assert!(
            AdminCommand::TargetsReconnect {
                target: "builder".into()
            }
            .requires_password()
        );
        assert!(
            AdminCommand::TargetsEvict {
                target: "builder".into()
            }
            .requires_password()
        );
        assert!(!AdminCommand::SessionsList { target: None }.requires_password());
        assert!(
            !AdminCommand::SessionsStop {
                session_id: "sess_a".into()
            }
            .requires_password()
        );
        assert!(!AdminCommand::ForwardsList.requires_password());
        assert!(
            !AdminCommand::ForwardsClose {
                forward_ids: vec!["fwd_a".into()]
            }
            .requires_password()
        );
    }
}
