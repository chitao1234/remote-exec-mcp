//! Fixed error facts. Extensions hold additional diagnostics, never aliases of
//! these fields; public JSON aliases are formed only by the error projection.
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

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
