use serde::{Deserialize, Serialize};

pub const CUSTOM_METHOD: &str = "remote-exec/admin";
pub const PASSWORD_ENV: &str = "REMOTE_EXEC_ADMIN_PASSWORD";

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(tag = "operation", rename_all = "snake_case", deny_unknown_fields)]
pub enum AdminCommand {
    Status,
    SessionsList { target: Option<String> },
    SessionsShow { session_id: String },
    SessionsStop { session_id: String },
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
    Sessions(Vec<AdminSession>),
    Session(AdminSession),
    Stop(AdminStopResult),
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

#[cfg(unix)]
pub(crate) fn local_endpoint(broker_id: &str) -> std::path::PathBuf {
    let name = broker_id.replace('-', "");
    std::env::temp_dir().join(format!("remote-exec-admin-{name}.sock"))
}

#[cfg(windows)]
pub(crate) fn local_endpoint(broker_id: &str) -> String {
    format!(r"\\.\pipe\remote-exec-admin-{}", broker_id.replace('-', ""))
}
