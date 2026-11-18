pub use crate::wire_contract::{ExecControlResponse, ExecPtySize, ExecStartRequest, ExecWarning};

/// An in-process finite stdin request. Wire streams carry only ExecWriteStart
/// metadata followed by RawData; this owned convenience type is not a TLV body.
#[derive(
    Debug, Clone, serde::Serialize, serde::Deserialize, schemars::JsonSchema, PartialEq, Eq,
)]
pub struct ExecWriteRequest {
    pub daemon_session_id: String,
    pub chars: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub pty_size: Option<ExecPtySize>,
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

#[cfg(test)]
mod tests {
    use super::{ExecStartRequest, ExecWriteRequest};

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
}
