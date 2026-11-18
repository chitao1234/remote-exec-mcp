//! Fixed error facts. Extensions hold additional diagnostics, never aliases of
//! these fields; public JSON aliases are formed only by the error projection.
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use super::{ForwardRole, TransferComplete};
use crate::id_tlv::extensions::Extensions;

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct SystemContext {
    pub kind: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub os_code: Option<i32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub endpoint: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct QuotaContext {
    pub scope: String,
    pub resource: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub same_owner_sessions: Option<u64>,
}

/// A leaf diagnostic for a secondary cleanup failure. It cannot recursively
/// carry another transfer or forward-cleanup result.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ErrorSummary {
    pub kind: String,
    pub code: String,
    pub message: String,
    pub retryable: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub retry_after_ms: Option<u32>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub target: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub instance_id: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub operation: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub request_id: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub system: Option<SystemContext>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub quota: Option<QuotaContext>,
    #[serde(default)]
    pub details: Extensions,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TransferUnconfirmed {}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", content = "value", rename_all = "snake_case")]
pub enum TransferOutcome {
    Snapshot(TransferComplete),
    Unconfirmed(TransferUnconfirmed),
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct TransferContext {
    pub outcome: TransferOutcome,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub cleanup_error: Option<ErrorSummary>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ForwardUnconfirmed {
    pub side: String,
    pub roles: Vec<ForwardRole>,
    pub error: ErrorSummary,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ForwardCleanupContext {
    pub listen_endpoint: String,
    pub connect_endpoint: String,
    pub unconfirmed: Vec<ForwardUnconfirmed>,
}
