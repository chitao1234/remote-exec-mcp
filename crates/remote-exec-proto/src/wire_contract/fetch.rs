//! Fetch-output control messages.

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

/// Request for the output delta since `delivered_offset`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct FetchRequest {
    /// First logical offset the caller has not seen.
    pub delivered_offset: u64,
    /// Maximum preview size in tokens.
    pub max_output_tokens: u32,
}

/// Compacted preview of an output delta.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct FetchResponse {
    /// First logical offset in the served window.
    pub from_offset: u64,
    /// Logical offset just past the served window.
    pub to_offset: u64,
    /// Total bytes produced by the session.
    pub total_bytes: u64,
    /// Compacted text.
    pub text: String,
    /// Whether the middle of the window was omitted.
    pub truncated: bool,
    /// Whether the served window intersects a gap.
    pub gap: bool,
    /// Full-output path, when the transcript exists.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub output_path: Option<String>,
    /// Oldest retained logical offset, when `gap` is true.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub earliest_offset: Option<u64>,
}
