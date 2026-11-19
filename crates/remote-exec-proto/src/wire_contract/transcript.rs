//! Transcript control messages.

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use super::TranscriptSeal;

/// Archive access is explicit: recovery never invents an offset-zero file.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum TranscriptOpenMode {
    CreateNew,
    Resume,
    Continue,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TranscriptOpen {
    pub public_session_id: String,
    pub mode: TranscriptOpenMode,
    /// Known logical end used only when continuing an absent archive.
    #[serde(default)]
    pub from_offset: u64,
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
    /// Immutable sealed result, if finalization has been saved.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub seal: Option<TranscriptSeal>,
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
    /// Oldest logical byte still present after retention or rebuilding.
    #[serde(default)]
    pub earliest_offset: u64,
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
    #[serde(default)]
    pub earliest_offset: u64,
    /// First logical offset in the payload.
    pub from_offset: u64,
    /// Physical file offset of the payload, excluding retained logical gaps.
    pub file_offset: u64,
    /// Payload length in bytes.
    pub length: u64,
    /// Total bytes produced.
    pub total_bytes: u64,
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
}
