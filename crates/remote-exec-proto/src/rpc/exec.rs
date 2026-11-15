pub use crate::wire_contract::{
    ExecControlResponse, ExecPtySize, ExecStartRequest, ExecWarning, ExecWriteRequest,
};

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

// Broker formatting and test collection types; daemon control RPCs return ExecControlResponse.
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

use super::WarningCode;

impl ExecWarning {
    pub fn new(code: WarningCode, message: impl Into<String>) -> Self {
        Self {
            code: code.wire_value().to_string(),
            message: message.into(),
        }
    }

    pub fn wire_code(&self) -> &str {
        &self.code
    }

    pub fn apply_patch_via_exec_command() -> Self {
        Self::new(
            WarningCode::ApplyPatchViaExecCommand,
            "Use apply_patch directly rather than through exec_command.",
        )
    }

    pub fn session_limit_approaching(target: &str, open_sessions: usize) -> Self {
        Self::new(
            WarningCode::ExecSessionLimitApproaching,
            format!("Target `{target}` now has {open_sessions} open exec sessions."),
        )
    }

    pub fn session_evicted(session_id: &str) -> Self {
        Self::new(
            WarningCode::ExecSessionEvicted,
            format!("Older exec session `{session_id}` was evicted to make room."),
        )
    }
}

#[derive(Debug, Clone, PartialEq)]
pub struct ExecRunningResponse {
    pub daemon_session_id: String,
    pub output: ExecOutputResponse,
}

#[derive(Debug, Clone, PartialEq)]
pub struct ExecCompletedResponse {
    pub output: ExecOutputResponse,
}

#[derive(Debug, Clone, PartialEq)]
pub enum ExecResponse {
    Running(ExecRunningResponse),
    Completed(ExecCompletedResponse),
}

impl Serialize for ExecResponse {
    fn serialize<S>(&self, serializer: S) -> Result<S::Ok, S::Error>
    where
        S: serde::Serializer,
    {
        let envelope = match self {
            ExecResponse::Running(response) => ExecResponseEnvelope {
                daemon_session_id: Some(response.daemon_session_id.clone()),
                output: response.output.clone(),
            },
            ExecResponse::Completed(response) => ExecResponseEnvelope {
                daemon_session_id: None,
                output: response.output.clone(),
            },
        };
        envelope.serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for ExecResponse {
    fn deserialize<D>(deserializer: D) -> Result<Self, D::Error>
    where
        D: serde::Deserializer<'de>,
    {
        let envelope = ExecResponseEnvelope::deserialize(deserializer)?;
        let running = envelope.output.running;
        match (running, envelope.daemon_session_id) {
            (true, Some(daemon_session_id)) if !daemon_session_id.is_empty() => {
                Ok(Self::Running(ExecRunningResponse {
                    daemon_session_id,
                    output: envelope.output,
                }))
            }
            (true, _) => Err(serde::de::Error::custom(
                "daemon returned malformed exec response: running response missing daemon_session_id",
            )),
            (false, None) => Ok(Self::Completed(ExecCompletedResponse {
                output: envelope.output,
            })),
            (false, Some(_)) => Err(serde::de::Error::custom(
                "daemon returned malformed exec response: completed response unexpectedly included daemon_session_id",
            )),
        }
    }
}

impl ExecResponse {
    pub fn running(&self) -> bool {
        self.output().running
    }

    pub fn output(&self) -> &ExecOutputResponse {
        match self {
            Self::Running(response) => &response.output,
            Self::Completed(response) => &response.output,
        }
    }

    pub fn daemon_session_id(&self) -> Option<&str> {
        match self {
            Self::Running(response) => Some(response.daemon_session_id.as_str()),
            Self::Completed(_) => None,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{
        ExecCompletedResponse, ExecOutputResponse, ExecResponse, ExecStartRequest, ExecWriteRequest,
    };

    #[test]
    fn exec_start_request_omits_none_fields() {
        let request = ExecStartRequest {
            cmd: "echo hi".to_string(),
            workdir: None,
            shell: None,
            tty: false,
            login: None,
        };

        let json = serde_json::to_value(&request).unwrap();

        assert_eq!(
            json,
            serde_json::json!({
                "cmd": "echo hi",
                "tty": false,
            })
        );
    }

    #[test]
    fn exec_write_request_omits_none_fields() {
        let request = ExecWriteRequest {
            daemon_session_id: "daemon-session-1".to_string(),
            chars: String::new(),
            pty_size: None,
        };

        let json = serde_json::to_value(&request).unwrap();

        assert_eq!(
            json,
            serde_json::json!({
                "daemon_session_id": "daemon-session-1",
                "chars": "",
            })
        );
    }

    #[test]
    fn exec_write_request_serializes_pty_size() {
        let request = ExecWriteRequest {
            daemon_session_id: "daemon-session-1".to_string(),
            chars: String::new(),
            pty_size: Some(super::ExecPtySize {
                rows: 33,
                cols: 101,
            }),
        };

        let json = serde_json::to_value(&request).unwrap();

        assert_eq!(
            json,
            serde_json::json!({
                "daemon_session_id": "daemon-session-1",
                "chars": "",
                "pty_size": {
                    "rows": 33,
                    "cols": 101,
                },
            })
        );
    }

    #[test]
    fn session_limit_warning_message_uses_supplied_open_session_count() {
        let warning = super::ExecWarning::session_limit_approaching("builder-a", 9);
        assert_eq!(warning.wire_code(), "exec_session_limit_approaching");
        assert_eq!(
            warning.message,
            "Target `builder-a` now has 9 open exec sessions."
        );
    }

    #[test]
    fn running_exec_response_requires_daemon_session_id() {
        let value = serde_json::json!({
            "daemon_instance_id": "inst",
            "running": true,
            "chunk_id": "chunk",
            "wall_time_seconds": 0.1,
            "exit_code": null,
            "original_token_count": 1,
            "output": "hi"
        });

        assert!(serde_json::from_value::<ExecResponse>(value).is_err());
    }

    #[test]
    fn completed_exec_response_rejects_daemon_session_id() {
        let value = serde_json::json!({
            "daemon_session_id": "daemon-session-1",
            "daemon_instance_id": "inst",
            "running": false,
            "chunk_id": null,
            "wall_time_seconds": 0.1,
            "exit_code": 0,
            "original_token_count": 1,
            "output": "done"
        });

        assert!(serde_json::from_value::<ExecResponse>(value).is_err());
    }

    #[test]
    fn completed_exec_response_omits_daemon_session_id() {
        let response = ExecResponse::Completed(ExecCompletedResponse {
            output: ExecOutputResponse {
                daemon_instance_id: "inst".to_string(),
                running: false,
                chunk_id: None,
                wall_time_seconds: 0.1,
                exit_code: Some(0),
                original_token_count: Some(1),
                output: "done".to_string(),
                warnings: Vec::new(),
            },
        });

        let value = serde_json::to_value(response).unwrap();

        assert!(value.get("daemon_session_id").is_none());
    }
}
