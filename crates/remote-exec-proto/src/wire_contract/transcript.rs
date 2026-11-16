//! Transcript control messages.

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use super::ExecExit;

/// Open or resume a transcript.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptOpen {
    /// Public session identifier.
    pub public_session_id: String,
}

/// Current state of a transcript.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum TranscriptStatus {
    /// The session is still running.
    Running,
    /// The session exited normally or was signalled.
    Exited,
    /// The session was lost because the daemon restarted.
    Lost,
}

/// Result of opening a transcript.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptOpenResult {
    /// Agent-visible transcript path.
    pub path: String,
    /// Bytes durably appended.
    pub received_offset: u64,
    /// Total bytes produced.
    pub total_bytes: u64,
    /// Oldest retained logical offset.
    pub earliest_offset: u64,
    /// Current session state.
    pub status: TranscriptStatus,
}

/// Header for an append frame. The payload follows the header.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptAppendHeader {
    /// Logical source offset of the first payload byte; preceding ExecGap ranges
    /// remain holes in that coordinate and occupy no file bytes.
    pub from_offset: u64,
    /// Payload length in bytes.
    pub length: u64,
}

/// Acknowledge the durable logical cursor after an append or ExecGap.
/// Transcript streams accept ExecGap/GapInfo without a payload; the gap
/// advances this source coordinate and consumes no physical transcript bytes.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptAck {
    /// Durable logical offset.
    pub through_offset: u64,
}

/// Read a logical byte range from the transcript.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptRead {
    /// First logical offset.
    pub from_offset: u64,
    /// Maximum bytes to return.
    pub max_bytes: u64,
}

/// Header for a read response. The payload follows the header.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptReadResult {
    /// First logical offset in the payload.
    pub from_offset: u64,
    /// Physical file offset of the payload, excluding retained logical gaps.
    pub file_offset: u64,
    /// Payload length in bytes.
    pub length: u64,
    /// Total bytes produced.
    pub total_bytes: u64,
}

/// Why a session ended.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum TerminalReason {
    /// The process exited.
    Exited,
    /// The daemon restarted.
    DaemonRestarted,
    /// The broker was lost.
    BrokerLost,
    /// The broker terminated the session to enforce its mapping capacity.
    CapacityEvicted,
    /// The session was abandoned.
    Abandoned,
}

/// Close a transcript.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptClose {
    /// Total bytes produced.
    pub total_bytes: u64,
    /// Terminal event.
    pub exit: ExecExit,
    /// Why the session ended.
    pub terminal_reason: TerminalReason,
}

/// Why a gap exists.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum GapReason {
    /// The replay window dropped the oldest bytes.
    ReplayOverflow,
    /// The transcript sink was unreachable.
    SinkOutage,
    /// Recovery found the local transcript no longer had bytes the agent had
    /// not received.
    TranscriptTrim,
}

/// One missing logical range.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct GapInfo {
    /// First missing logical offset.
    pub from_offset: u64,
    /// One past the last missing logical offset.
    pub to_offset: u64,
    /// Why the range is missing.
    pub reason: GapReason,
}

/// Replay state on reattach.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ReplayInfo {
    /// Oldest retained logical offset.
    pub earliest_offset: u64,
    /// Total bytes produced.
    pub total_bytes: u64,
    /// Known gaps.
    pub gaps: Vec<GapInfo>,
}

/// Acknowledge output the broker has durably forwarded.
/// The daemon echoes a terminal acknowledgement after retiring the session.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecAck {
    /// Durable logical offset.
    pub through_offset: u64,
    /// Broker: all output and the exit event were received. Daemon reply: the
    /// session and its ownership slot have been retired.
    pub terminal: bool,
    /// The broker completed a caller fetch and advanced its durable cursor.
    #[serde(default)]
    pub caller_fetch: bool,
}

/// Attach to a session output stream, starting at a logical offset.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ExecAttach {
    /// Daemon-local session identifier.
    pub daemon_session_id: String,
    /// First logical offset the broker has not received.
    pub from_offset: u64,
}
