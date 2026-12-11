//! In-process aggregates for operations that send metadata and `RawData` separately.

use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Deserialize, Serialize, PartialEq, Eq)]
pub struct FileReadResponse {
    pub output: String,
    pub lines_returned: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub total_lines: Option<u64>,
    pub eof: bool,
}

#[derive(Debug, Clone, Deserialize, Serialize, PartialEq, Eq)]
pub struct FileWriteRequest {
    pub path: String,
    pub content: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub encoding: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ImageReadResponse {
    pub mime_type: String,
    pub bytes: crate::id_tlv::value::Binary,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub detail: Option<String>,
}
