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
    /// Return known gaps intersecting this logical offset and later.
    #[serde(default)]
    pub gaps_from_offset: u64,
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
    /// Present on protocol minor 2 and later.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub gaps: Option<Vec<GapInfo>>,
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

#[cfg(test)]
mod tests {
    use super::*;
    use crate::id_tlv::value::{decode, encode};

    #[test]
    fn transcript_gap_listing_is_optional_until_minor_two() {
        let open = TranscriptOpen {
            public_session_id: "session".into(),
            mode: TranscriptOpenMode::Resume,
            from_offset: 0,
            gaps_from_offset: 12,
        };
        let minor_one = encode(&open, 1).unwrap();
        let decoded: TranscriptOpen = decode(&minor_one, 1).unwrap();
        assert_eq!(decoded.gaps_from_offset, 0);

        let minor_two = encode(&open, 2).unwrap();
        let decoded: TranscriptOpen = decode(&minor_two, 2).unwrap();
        assert_eq!(decoded.gaps_from_offset, 12);

        let result = TranscriptOpenResult {
            path: "session.log".into(),
            received_offset: 20,
            total_bytes: 20,
            earliest_offset: 0,
            seal: None,
            gaps: Some(vec![GapInfo {
                from_offset: 12,
                to_offset: 16,
                reason: GapReason::ReplayOverflow,
            }]),
        };
        let minor_one = encode(&result, 1).unwrap();
        let decoded: TranscriptOpenResult = decode(&minor_one, 1).unwrap();
        assert_eq!(decoded.gaps, None);

        let minor_two = encode(&result, 2).unwrap();
        let decoded: TranscriptOpenResult = decode(&minor_two, 2).unwrap();
        assert_eq!(decoded.gaps, result.gaps);
    }
}
