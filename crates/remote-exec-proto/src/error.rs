//! Shared structured error type used from the host to the MCP boundary.

use std::borrow::Cow;
use std::fmt;

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::generated::contract::ErrorKind;
use crate::rpc::RpcErrorCode;

/// Stable wire code, or an opaque code that is not in the catalogue.
#[derive(Debug, Clone, PartialEq, Eq, Hash, Serialize, Deserialize, JsonSchema)]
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
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct Error {
    /// Stable error kind.
    #[schemars(with = "String")]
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
    pub fn from_wire(wire: &crate::wire_contract::Error) -> Self {
        let code = DomainCode::raw(wire.code.clone());
        let known = RpcErrorCode::from_wire_value(&wire.code);
        if known.is_none() {
            let details = if wire.details.is_null() {
                serde_json::json!({ "raw_code": wire.code })
            } else {
                let mut details = wire.details.clone();
                if let serde_json::Value::Object(object) = &mut details {
                    object.insert(
                        "raw_code".to_string(),
                        serde_json::Value::String(wire.code.clone()),
                    );
                }
                details
            };
            return Self {
                kind: ErrorKind::Internal,
                code,
                message: wire.message.clone(),
                details,
                retryable: wire.retryable,
                retry_after_ms: wire.retry_after_ms,
                target: wire.target.clone(),
                instance_id: wire.instance_id.clone(),
                operation: wire.operation.clone(),
                request_id: wire.request_id.clone(),
            };
        }
        Self {
            kind: known.map(RpcErrorCode::kind).unwrap_or(ErrorKind::Internal),
            code,
            message: wire.message.clone(),
            details: wire.details.clone(),
            retryable: wire.retryable,
            retry_after_ms: wire.retry_after_ms,
            target: wire.target.clone(),
            instance_id: wire.instance_id.clone(),
            operation: wire.operation.clone(),
            request_id: wire.request_id.clone(),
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

#[cfg(test)]
mod tests {
    use super::Error;
    use crate::generated::contract::ErrorKind;
    use crate::wire_contract::Error as WireError;

    fn wire_error(code: &str, details: serde_json::Value) -> WireError {
        WireError {
            kind: "invalid_input".to_string(),
            code: code.to_string(),
            message: "boom".to_string(),
            details,
            retryable: true,
            retry_after_ms: Some(25),
            target: Some("builder".to_string()),
            instance_id: Some("instance".to_string()),
            operation: Some("exec_command".to_string()),
            request_id: Some("req_1".to_string()),
        }
    }

    #[test]
    fn known_wire_errors_preserve_structured_fields() {
        let decoded = Error::from_wire(&wire_error(
            "bad_request",
            serde_json::json!({"field": "x"}),
        ));
        assert_eq!(decoded.kind, ErrorKind::InvalidInput);
        assert_eq!(decoded.code.as_str(), "bad_request");
        assert_eq!(decoded.details, serde_json::json!({"field": "x"}));
        assert!(decoded.retryable);
        assert_eq!(decoded.retry_after_ms, Some(25));
        assert_eq!(decoded.target.as_deref(), Some("builder"));
        assert_eq!(decoded.instance_id.as_deref(), Some("instance"));
        assert_eq!(decoded.operation.as_deref(), Some("exec_command"));
        assert_eq!(decoded.request_id.as_deref(), Some("req_1"));
    }

    #[test]
    fn unknown_wire_errors_become_internal_with_raw_code() {
        let decoded = Error::from_wire(&wire_error("mystery", serde_json::json!({"field": "x"})));
        assert_eq!(decoded.kind, ErrorKind::Internal);
        assert_eq!(decoded.code.as_str(), "mystery");
        assert_eq!(
            decoded.details,
            serde_json::json!({"field": "x", "raw_code": "mystery"})
        );
        assert_eq!(decoded.operation.as_deref(), Some("exec_command"));
    }

    #[test]
    fn unknown_wire_errors_without_details_keep_raw_code() {
        let decoded = Error::from_wire(&wire_error("mystery", serde_json::Value::Null));
        assert_eq!(decoded.kind, ErrorKind::Internal);
        assert_eq!(decoded.details, serde_json::json!({"raw_code": "mystery"}));
    }
}
