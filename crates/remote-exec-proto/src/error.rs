//! Shared structured error type used from the host to the MCP boundary.

use std::borrow::Cow;
use std::fmt;

use serde::{Deserialize, Serialize};

use crate::generated::contract::ErrorKind;
use crate::rpc::RpcErrorCode;

/// Stable wire code, or an opaque code that is not in the catalogue.
#[derive(Debug, Clone, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(transparent)]
pub struct DomainCode(Cow<'static, str>);

impl DomainCode {
    /// Catalogued code.
    pub fn known(code: RpcErrorCode) -> Self {
        Self(Cow::Borrowed(code.wire_value()))
    }

    /// Code that is not in the catalogue, kept for diagnostics.
    pub fn raw(value: impl Into<String>) -> Self {
        Self(Cow::Owned(value.into()))
    }

    /// Wire string.
    pub fn as_str(&self) -> &str {
        &self.0
    }
}

impl fmt::Display for DomainCode {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

/// One error with a stable kind, code, message, and optional edge context.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Error {
    /// Stable error kind.
    pub kind: ErrorKind,
    /// Stable wire code.
    pub code: DomainCode,
    /// Human-readable message.
    pub message: String,
    /// Structured detail for callers and logs.
    #[serde(default, skip_serializing_if = "serde_json::Value::is_null")]
    pub details: serde_json::Value,
    /// Whether a retry may succeed.
    pub retryable: bool,
    /// Optional retry delay hint.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub retry_after_ms: Option<u32>,
    /// Target selected by the caller.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub target: Option<String>,
    /// Daemon instance that produced the error, when known.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub instance_id: Option<String>,
    /// Operation name.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub operation: Option<String>,
    /// Request correlation id.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub request_id: Option<String>,
}

impl Error {
    /// Build from a catalogued code.
    pub fn new(code: RpcErrorCode, message: impl Into<String>) -> Self {
        Self {
            kind: code.kind(),
            code: DomainCode::known(code),
            message: message.into(),
            details: serde_json::Value::Null,
            retryable: code.retryable(),
            retry_after_ms: None,
            target: None,
            instance_id: None,
            operation: None,
            request_id: None,
        }
    }

    /// Build an internal error for a catalogued code.
    pub fn internal(code: RpcErrorCode, message: impl Into<String>) -> Self {
        Self {
            kind: ErrorKind::Internal,
            retryable: false,
            ..Self::new(code, message)
        }
    }

    /// Build an internal error for a code that is not in the catalogue.
    pub fn unknown(code: impl Into<String>, message: impl Into<String>) -> Self {
        let code = code.into();
        Self {
            kind: ErrorKind::Internal,
            code: DomainCode::raw(code.clone()),
            message: message.into(),
            details: serde_json::json!({ "raw_code": code }),
            retryable: false,
            retry_after_ms: None,
            target: None,
            instance_id: None,
            operation: None,
            request_id: None,
        }
    }

    /// Decode the transport-neutral wire error into the richer host error.
    pub fn from_wire(kind: &str, code: &str, message: impl Into<String>, retryable: bool) -> Self {
        let kind = match kind {
            "invalid_input" => ErrorKind::InvalidInput,
            "not_found" => ErrorKind::NotFound,
            "permission_denied" => ErrorKind::PermissionDenied,
            "conflict" => ErrorKind::Conflict,
            "unavailable" => ErrorKind::Unavailable,
            "timeout" => ErrorKind::Timeout,
            "resource_exhausted" => ErrorKind::ResourceExhausted,
            "unsupported" => ErrorKind::Unsupported,
            _ => ErrorKind::Internal,
        };
        Self {
            kind,
            code: DomainCode::raw(code),
            message: message.into(),
            details: serde_json::Value::Null,
            retryable,
            retry_after_ms: None,
            target: None,
            instance_id: None,
            operation: None,
            request_id: None,
        }
    }

    /// Attach structured details.
    pub fn with_details(mut self, details: serde_json::Value) -> Self {
        self.details = details;
        self
    }

    /// Attach the caller-selected target.
    pub fn with_target(mut self, target: impl Into<String>) -> Self {
        self.target = Some(target.into());
        self
    }

    /// Attach the daemon instance id.
    pub fn with_instance_id(mut self, instance_id: impl Into<String>) -> Self {
        self.instance_id = Some(instance_id.into());
        self
    }

    /// Attach the operation name.
    pub fn with_operation(mut self, operation: impl Into<String>) -> Self {
        self.operation = Some(operation.into());
        self
    }

    /// Attach the request correlation id.
    pub fn with_request_id(mut self, request_id: impl Into<String>) -> Self {
        self.request_id = Some(request_id.into());
        self
    }

    /// HTTP status derived from the kind at the daemon edge.
    pub fn status(&self) -> u16 {
        self.kind.status()
    }

    /// Stable wire code.
    pub fn wire_code(&self) -> &str {
        self.code.as_str()
    }

    /// Plain text rendering for MCP content.
    pub fn render_text(&self) -> String {
        format!(
            "{} ({}): {}",
            self.code.as_str(),
            self.kind.as_str(),
            self.message
        )
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}: {}", self.code.as_str(), self.message)
    }
}

impl std::error::Error for Error {}
