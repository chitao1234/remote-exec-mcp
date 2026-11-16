//! Exec source facts and resource ownership. Tagged values cannot contain
//! competing exit, failure, and completion flags.

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use super::{Error, ExecStartRequest};

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", content = "value", rename_all = "snake_case")]
pub enum ProcessExit {
    Code(i32),
    Signal(i32),
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct CaptureFailure {
    pub error: Error,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub process_exit: Option<ProcessExit>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", content = "value", rename_all = "snake_case")]
pub enum SourceOutcome {
    Exited(ProcessExit),
    CaptureFailed(CaptureFailure),
}

/// The one immutable result published by a source after capture finalization.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct SourceTerminal {
    /// Logical end of output accepted by the source. CaptureFailed can leave
    /// part of this range unavailable; it never claims those bytes were saved.
    pub final_offset: u64,
    pub outcome: SourceOutcome,
    pub wall_time_ms: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum ExecLossReason {
    SourceGone,
    DaemonRestarted,
    ReplayUnavailable,
    EndpointRemoved,
    ArchiveUnavailable,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecSourceLost {
    pub reason: ExecLossReason,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<Error>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub known_terminal: Option<SourceTerminal>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", content = "value", rename_all = "snake_case")]
pub enum BrokerCompletion {
    Captured(SourceTerminal),
    SourceLost(ExecSourceLost),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum ExecCloseCause {
    Cancelled,
    CapacityEvicted,
    OwnerExpired,
    Abandoned,
    Stopped,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecResume {
    pub daemon_session_id: String,
    pub from_offset: u64,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", content = "value", rename_all = "snake_case")]
pub enum ExecOpen {
    Start(ExecStartRequest),
    Resume(ExecResume),
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecTakeover {}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecProgress {
    pub through_offset: u64,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecActivity {
    pub daemon_session_id: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecActivityAck {}

/// A replay read failure does not rewrite an already committed source result.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecReadFailure {
    pub error: Error,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub known_terminal: Option<SourceTerminal>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", content = "value", rename_all = "snake_case")]
pub enum ExecReleaseMode {
    Committed(u64),
    Abandon(ExecCloseCause),
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecRelease {
    pub daemon_session_id: String,
    pub mode: ExecReleaseMode,
}

/// Returned only after the actual source registry and resource guards release.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecReleased {}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecStop {
    pub daemon_session_id: String,
    pub cause: ExecCloseCause,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecStopped {}

/// Seal archive data and the exact captured result without inventing an exit.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptSeal {
    pub completion: BrokerCompletion,
    pub captured_through: u64,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub close_cause: Option<ExecCloseCause>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptSealed {}
