use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::port_forward::ForwardId;
use crate::port_tunnel::TunnelForwardProtocol;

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

impl ForwardPortsInput {
    pub fn action(&self) -> ForwardPortsAction {
        match self {
            Self::Open { .. } => ForwardPortsAction::Open,
            Self::List { .. } => ForwardPortsAction::List,
            Self::Close { .. } => ForwardPortsAction::Close,
        }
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

impl From<ForwardPortProtocol> for TunnelForwardProtocol {
    fn from(value: ForwardPortProtocol) -> Self {
        match value {
            ForwardPortProtocol::Tcp => Self::Tcp,
            ForwardPortProtocol::Udp => Self::Udp,
        }
    }
}

impl From<TunnelForwardProtocol> for ForwardPortProtocol {
    fn from(value: TunnelForwardProtocol) -> Self {
        match value {
            TunnelForwardProtocol::Tcp => Self::Tcp,
            TunnelForwardProtocol::Udp => Self::Udp,
        }
    }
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

#[derive(Debug, Clone, Serialize, JsonSchema)]
pub struct ForwardPortEntry {
    pub forward_id: ForwardId,
    pub listen_side: String,
    pub listen_endpoint: String,
    pub connect_side: String,
    pub connect_endpoint: String,
    pub protocol: ForwardPortProtocol,
    pub status: ForwardPortStatus,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub last_error: Option<String>,
    pub phase: ForwardPortPhase,
    pub listen_state: ForwardPortSideState,
    pub connect_state: ForwardPortSideState,
    pub active_tcp_streams: u64,
    #[serde(skip)]
    #[schemars(skip)]
    pub dropped_tcp_streams: u64,
    #[serde(skip)]
    #[schemars(skip)]
    pub dropped_udp_datagrams: u64,
    pub reconnect_attempts: u64,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub last_reconnect_at: Option<Timestamp>,
    pub limits: ForwardPortLimitSummary,
}

#[derive(Debug, Clone, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(transparent)]
pub struct Timestamp(String);

impl Timestamp {
    pub fn now() -> Self {
        Self(
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap_or_default()
                .as_secs()
                .to_string(),
        )
    }

    pub fn from_unix_secs(secs: u64) -> Self {
        Self(secs.to_string())
    }
}

#[derive(Debug, Clone, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum ForwardPortStatus {
    Open,
    Closed,
    Failed,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum ForwardPortPhase {
    Opening,
    Ready,
    Reconnecting,
    Draining,
    Closing,
    Closed,
    Failed,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum ForwardPortSideRole {
    Listen,
    Connect,
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum ForwardPortSideHealth {
    Starting,
    Ready,
    Reconnecting,
    Degraded,
    Closed,
    Failed,
}

#[derive(Debug, Clone, Serialize, JsonSchema, PartialEq, Eq)]
pub struct ForwardPortSideState {
    pub side: String,
    pub role: ForwardPortSideRole,
    #[serde(skip)]
    #[schemars(skip)]
    pub generation: u64,
    pub health: ForwardPortSideHealth,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub last_error: Option<String>,
}

#[derive(Debug, Clone, Copy, Serialize, JsonSchema, PartialEq, Eq)]
pub struct ForwardPortLimitSummary {
    pub max_active_tcp_streams: u64,
    pub max_udp_peers: u64,
    pub max_pending_tcp_bytes_per_stream: u64,
    pub max_pending_tcp_bytes_per_forward: u64,
    pub max_tunnel_queued_bytes: u64,
    pub max_reconnecting_forwards: usize,
}

impl ForwardPortEntry {
    pub fn new_open(
        forward_id: ForwardId,
        listen_side: String,
        listen_endpoint: String,
        connect_side: String,
        connect_endpoint: String,
        protocol: ForwardPortProtocol,
        limits: ForwardPortLimitSummary,
    ) -> Self {
        Self {
            forward_id,
            listen_side: listen_side.clone(),
            listen_endpoint,
            connect_side: connect_side.clone(),
            connect_endpoint,
            protocol,
            status: ForwardPortStatus::Open,
            last_error: None,
            phase: ForwardPortPhase::Ready,
            listen_state: ForwardPortSideState {
                side: listen_side,
                role: ForwardPortSideRole::Listen,
                generation: 1,
                health: ForwardPortSideHealth::Ready,
                last_error: None,
            },
            connect_state: ForwardPortSideState {
                side: connect_side,
                role: ForwardPortSideRole::Connect,
                generation: 1,
                health: ForwardPortSideHealth::Ready,
                last_error: None,
            },
            active_tcp_streams: 0,
            dropped_tcp_streams: 0,
            dropped_udp_datagrams: 0,
            reconnect_attempts: 0,
            last_reconnect_at: None,
            limits,
        }
    }
}
