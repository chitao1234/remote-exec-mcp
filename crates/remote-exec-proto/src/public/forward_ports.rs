use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::port_forward::ForwardId;

#[derive(Debug, Clone, Deserialize, Serialize, JsonSchema)]
pub struct ForwardUnconfirmed {
    pub side: String,
    pub roles: Vec<crate::wire_contract::ForwardRole>,
    pub error: crate::error::Error,
}

#[derive(Debug, Clone, Deserialize, Serialize, JsonSchema)]
pub struct ForwardCleanupResult {
    pub listen_endpoint: String,
    pub connect_endpoint: String,
    pub unconfirmed: Vec<ForwardUnconfirmed>,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(tag = "action", rename_all = "snake_case", deny_unknown_fields)]
pub enum ForwardPortsInput {
    Open {
        listen_side: String,
        connect_side: String,
        forwards: Vec<ForwardPortSpec>,
    },
    List {
        #[serde(default)]
        listen_side: Option<String>,
        #[serde(default)]
        connect_side: Option<String>,
        #[serde(default)]
        forward_ids: Vec<ForwardId>,
    },
    Close {
        forward_ids: Vec<ForwardId>,
    },
}

// The Anthropic API rejects oneOf/allOf/anyOf at the top level of tool input
// schemas, and schemars generates a top-level oneOf for internally-tagged enums.
// We produce a flat object schema instead; serde deserialization still enforces
// the per-action field requirements.
impl JsonSchema for ForwardPortsInput {
    fn schema_name() -> std::borrow::Cow<'static, str> {
        std::borrow::Cow::Borrowed("ForwardPortsInput")
    }

    fn json_schema(generator: &mut schemars::SchemaGenerator) -> schemars::Schema {
        let spec_schema = generator.subschema_for::<ForwardPortSpec>();

        serde_json::json!({
            "type": "object",
            "properties": {
                "action": {
                    "type": "string",
                    "enum": ["open", "list", "close"],
                    "description": "The action to perform."
                },
                "listen_side": {
                    "type": "string",
                    "description": "Target name or \"local\" for the listening side. Required for open, optional filter for list."
                },
                "connect_side": {
                    "type": "string",
                    "description": "Target name or \"local\" for the connecting side. Required for open, optional filter for list."
                },
                "forwards": {
                    "type": "array",
                    "items": spec_schema,
                    "description": "Port forward specifications. Required for open."
                },
                "forward_ids": {
                    "type": "array",
                    "items": { "type": "string" },
                    "description": "Forward IDs to list or close. Required for close, optional filter for list."
                }
            },
            "required": ["action"]
        })
        .try_into()
        .expect("forward_ports flat schema is a valid JSON Schema object")
    }
}

#[derive(Debug, Clone, Deserialize, Serialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct ForwardPortSpec {
    pub listen_endpoint: String,
    pub connect_endpoint: String,
    pub protocol: ForwardPortProtocol,
}

#[derive(Debug, Clone, Copy, Default, Deserialize, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum ForwardPortProtocol {
    #[default]
    Tcp,
    Udp,
}

#[derive(Debug, Clone, Serialize, JsonSchema)]
pub struct ForwardPortsResult {
    pub action: ForwardPortsAction,
    pub forwards: Vec<ForwardPortEntry>,
}

#[derive(Debug, Clone, Copy, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum ForwardPortsAction {
    Open,
    List,
    Close,
}

/// A snapshot of one broker-owned forward runtime.
#[derive(Debug, Clone, Deserialize, Serialize, JsonSchema)]
pub struct ForwardPortEntry {
    pub forward_id: ForwardId,
    pub listen_side: String,
    pub listen_endpoint: String,
    pub connect_side: String,
    pub connect_endpoint: String,
    pub protocol: ForwardPortProtocol,
    /// Current lifecycle, projected from the runtime and its actual resources.
    pub phase: ForwardPortPhase,
    /// Current recovery diagnostic or the retained terminal failure.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<crate::error::Error>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub cleanup: Option<ForwardCleanupResult>,
    pub active_tcp_streams: u64,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum ForwardPortPhase {
    Opening,
    Ready,
    Reconnecting,
    /// Local resource owners are still stopping or awaiting remote confirmation.
    Closing,
    /// Local resources ended and remote removal was confirmed.
    Closed,
    /// Terminal failure; cleanup-unconfirmed errors mean remote release is unknown.
    Failed,
}
