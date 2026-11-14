//! Port-forward control messages.

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use super::Error;

/// Transport protocol of a forward.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum ForwardProtocol {
    /// Stream-oriented TCP.
    Tcp,
    /// Datagram-oriented UDP.
    Udp,
}

/// Role of this daemon for a forward.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
#[schemars(rename_all = "snake_case")]
pub enum ForwardRole {
    /// Bind the listen endpoint and open streams on accept.
    Listen,
    /// Dial the destination when the broker opens a stream.
    Connect,
}

/// Register a forward.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ForwardRegister {
    /// Opaque forward identifier.
    pub forward_id: String,
    /// Role of the receiving daemon.
    pub role: ForwardRole,
    /// Transport protocol.
    pub protocol: ForwardProtocol,
    /// Listen endpoint on the listen side.
    pub listen_endpoint: String,
    /// Destination endpoint on the connect side.
    pub connect_endpoint: String,
    /// Optional per-forward stream cap.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub max_streams: Option<u32>,
    /// Optional per-stream queued-byte cap.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub max_pending_tcp_bytes_per_stream: Option<u64>,
    /// Optional per-forward queued-byte cap.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub max_pending_tcp_bytes_per_forward: Option<u64>,
    /// Optional forward-stream queued-byte cap.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub max_forward_queued_bytes: Option<u64>,
    /// Optional per-forward UDP peer cap.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub max_udp_peers: Option<u32>,
}

/// Remove a forward.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ForwardRemove {
    /// Opaque forward identifier.
    pub forward_id: String,
}

/// Result of registering a forward.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ForwardRegisterAck {
    /// Opaque forward identifier.
    pub forward_id: String,
    /// Bound listen endpoint selected by the daemon, when this was the listen side.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub listen_endpoint: Option<String>,
    /// Failure, or `None` when registration succeeded.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<Error>,
}

/// Result of removing a forward.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ForwardRemoveAck {
    /// Opaque forward identifier.
    pub forward_id: String,
}

/// Open a forwarded TCP stream on the listen side.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ForwardAccept {
    /// Opaque forward identifier.
    pub forward_id: String,
    /// Broker-visible stream sequence.
    pub stream_seq: u64,
    /// Peer address.
    pub peer: String,
}

/// Open a forwarded TCP stream on the connect side.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct ForwardDial {
    /// Opaque forward identifier.
    pub forward_id: String,
    /// Broker-visible stream sequence.
    pub stream_seq: u64,
    /// Peer address.
    pub peer: String,
}

/// Header for a UDP datagram frame. The payload follows the header.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct DatagramHeader {
    /// Peer address.
    pub peer: String,
    /// Payload length in bytes.
    pub length: u32,
}
