//! Shared structured error type used from the host to the MCP boundary.

use std::borrow::Cow;
use std::fmt;

use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

use crate::generated::contract::ErrorKind;
use crate::id_tlv::extensions::{ExtensionValue, Extensions};
use crate::rpc::RpcErrorCode;
use crate::wire_contract::{
    ErrorSummary, ForwardCleanupContext, QuotaContext, SystemContext, TransferContext,
    TransferOutcome, TransferUnconfirmed,
};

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
#[derive(Debug, Clone, PartialEq, Deserialize, JsonSchema)]
pub struct Error {
    /// Stable error kind.
    #[schemars(with = "String")]
    pub kind: ErrorKind,
    /// Stable wire code.
    pub code: DomainCode,
    /// Human-readable message.
    pub message: String,
    /// Structured detail for callers and logs.
    #[serde(default, skip_serializing_if = "Extensions::is_empty")]
    pub details: Extensions,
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
    #[serde(default, skip_serializing_if = "Option::is_none")]
    #[schemars(skip)]
    pub system: Option<SystemContext>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    #[schemars(skip)]
    pub quota: Option<QuotaContext>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    #[schemars(skip)]
    pub transfer: Option<TransferContext>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    #[schemars(skip)]
    pub forward_cleanup: Option<ForwardCleanupContext>,
}

impl Error {
    /// Build from a catalogued code.
    pub fn new(code: RpcErrorCode, message: impl Into<String>) -> Self {
        Self {
            kind: code.kind(),
            code: DomainCode::known(code),
            message: message.into(),
            details: Extensions::new(),
            retryable: code.retryable(),
            retry_after_ms: None,
            target: None,
            instance_id: None,
            operation: None,
            request_id: None,
            system: None,
            quota: None,
            transfer: None,
            forward_cleanup: None,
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
        Self {
            code: DomainCode::raw(code),
            ..Self::internal(RpcErrorCode::Internal, message)
        }
    }

    /// Decode the transport-neutral wire error into the richer host error.
    pub fn from_wire(wire: &crate::wire_contract::Error) -> Self {
        Self {
            kind: ErrorKind::from_wire_value(&wire.kind)
                .or_else(|| RpcErrorCode::from_wire_value(&wire.code).map(RpcErrorCode::kind))
                .unwrap_or(ErrorKind::Internal),
            code: DomainCode::raw(wire.code.clone()),
            message: wire.message.clone(),
            details: wire.details.clone(),
            retryable: wire.retryable,
            retry_after_ms: wire.retry_after_ms,
            target: wire.target.clone(),
            instance_id: wire.instance_id.clone(),
            operation: wire.operation.clone(),
            request_id: wire.request_id.clone(),
            system: wire.system.clone(),
            quota: wire.quota.clone(),
            transfer: wire.transfer.clone(),
            forward_cleanup: wire.forward_cleanup.clone(),
        }
    }

    /// Attach structured details.
    pub fn with_details(mut self, details: serde_json::Value) -> Self {
        self.details = Extensions::from_json_object(&details).unwrap_or_else(|_| {
            let mut extensions = Extensions::new();
            extensions.insert(
                "original_details",
                ExtensionValue::from_json(&details)
                    .expect("error detail nesting must fit its binary representation"),
            );
            extensions
        });
        self
    }

    pub fn with_extension(mut self, name: impl Into<String>, value: ExtensionValue) -> Self {
        self.details.insert(name, value);
        self
    }
    pub fn with_system(mut self, context: SystemContext) -> Self {
        self.system = Some(context);
        self
    }
    pub fn with_quota(
        mut self,
        scope: impl Into<String>,
        resource: impl Into<String>,
        same_owner_sessions: Option<u64>,
    ) -> Self {
        self.quota = Some(QuotaContext {
            scope: scope.into(),
            resource: resource.into(),
            same_owner_sessions,
        });
        self
    }
    pub fn with_transfer_snapshot(
        mut self,
        snapshot: crate::wire_contract::TransferComplete,
    ) -> Self {
        let cleanup_error = self
            .transfer
            .take()
            .and_then(|context| context.cleanup_error);
        self.transfer = Some(TransferContext {
            outcome: TransferOutcome::Snapshot(snapshot),
            cleanup_error,
        });
        self
    }
    pub fn with_transfer_unconfirmed(mut self, cleanup_error: Option<&Self>) -> Self {
        let cleanup_error = cleanup_error.map(Self::summary).or_else(|| {
            self.transfer
                .take()
                .and_then(|context| context.cleanup_error)
        });
        self.transfer = Some(TransferContext {
            outcome: TransferOutcome::Unconfirmed(TransferUnconfirmed {}),
            cleanup_error,
        });
        self
    }
    /// Secondary cleanup diagnostics are leaves; the primary error remains the
    /// owner of transfer/forward outcomes and is never replaced by this summary.
    pub fn summary(&self) -> ErrorSummary {
        ErrorSummary {
            kind: self.kind.as_str().into(),
            code: self.code.as_str().into(),
            message: self.message.clone(),
            retryable: self.retryable,
            retry_after_ms: self.retry_after_ms,
            target: self.target.clone(),
            instance_id: self.instance_id.clone(),
            operation: self.operation.clone(),
            request_id: self.request_id.clone(),
            details: self.details.clone(),
            system: self.system.clone(),
            quota: self.quota.clone(),
        }
    }

    /// MCP/CLI projection. Internal codecs keep the fixed contexts typed and
    /// never serialize these compatibility aliases.
    pub fn public_details(&self) -> serde_json::Value {
        let mut details = base_details(&self.details, self.system.as_ref(), self.quota.as_ref());
        if let Some(context) = &self.transfer {
            for name in [
                "partial",
                "entries_copied",
                "files_copied",
                "directories_copied",
                "bytes_copied",
                "destination_state",
                "committed_paths",
                "destination_outcome",
                "destination_may_have_changed",
                "cleanup_error",
            ] {
                details.remove(name);
            }
            match &context.outcome {
                TransferOutcome::Snapshot(partial) => {
                    details.insert("partial".into(), serde_json::json!(partial));
                    details.insert("entries_copied".into(), partial.entries.into());
                    details.insert("files_copied".into(), partial.files.into());
                    details.insert("directories_copied".into(), partial.directories.into());
                    details.insert("bytes_copied".into(), partial.bytes.into());
                    details.insert(
                        "destination_state".into(),
                        serde_json::json!(partial.destination_state),
                    );
                    details.insert(
                        "committed_paths".into(),
                        serde_json::json!(partial.committed_roots),
                    );
                }
                TransferOutcome::Unconfirmed(_) => {
                    details.insert("destination_outcome".into(), "unconfirmed".into());
                    details.insert("destination_may_have_changed".into(), true.into());
                }
            }
            if let Some(cleanup) = &context.cleanup_error {
                details.insert("cleanup_error".into(), summary_public(cleanup));
            }
        }
        if let Some(context) = &self.forward_cleanup {
            let pending: Vec<_> = context.unconfirmed.iter().map(|entry| {
                let endpoint = if entry.roles.contains(&crate::wire_contract::ForwardRole::Listen) { &context.listen_endpoint } else { &context.connect_endpoint };
                serde_json::json!({"side": entry.side, "roles": entry.roles, "endpoint": endpoint,
                    "listen_endpoint": context.listen_endpoint, "connect_endpoint": context.connect_endpoint,
                    "error": summary_public(&entry.error)})
            }).collect();
            if self.code.as_str() == RpcErrorCode::ForwardCleanupUnconfirmed.wire_value() {
                details.insert("unconfirmed".into(), pending.into());
            } else {
                let code = RpcErrorCode::ForwardCleanupUnconfirmed;
                details.insert("cleanup".into(), serde_json::json!({"kind": code.kind().as_str(), "code":code.wire_value(),
                    "message":"local forward ended; remote resource release is unconfirmed", "retryable":code.retryable(),
                    "details":{"unconfirmed":pending}}));
            }
        }
        details.into()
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

fn base_details(
    details: &Extensions,
    system: Option<&SystemContext>,
    quota: Option<&QuotaContext>,
) -> serde_json::Map<String, serde_json::Value> {
    let mut result = match details.to_json() {
        serde_json::Value::Object(fields) => fields,
        _ => serde_json::Map::new(),
    };
    if let Some(system) = system {
        for name in ["system_error", "os_code", "endpoint", "address_in_use"] {
            result.remove(name);
        }
        result.insert("system_error".into(), system.kind.clone().into());
        if let Some(code) = system.os_code {
            result.insert("os_code".into(), code.into());
        }
        if let Some(endpoint) = &system.endpoint {
            result.insert("endpoint".into(), endpoint.clone().into());
            if system.kind == "address_in_use" {
                result.insert("address_in_use".into(), endpoint.clone().into());
            }
        }
    }
    if let Some(quota) = quota {
        result.remove("same_owner_sessions");
        result.insert("limit".into(), quota.scope.clone().into());
        result.insert("resource".into(), quota.resource.clone().into());
        if let Some(count) = quota.same_owner_sessions {
            result.insert("same_owner_sessions".into(), count.into());
        }
    }
    result
}
#[derive(Serialize)]
struct PublicError<'a> {
    kind: &'a str,
    code: &'a str,
    message: &'a str,
    #[serde(skip_serializing_if = "Option::is_none")]
    details: Option<serde_json::Value>,
    retryable: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    retry_after_ms: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    target: Option<&'a str>,
    #[serde(skip_serializing_if = "Option::is_none")]
    instance_id: Option<&'a str>,
    #[serde(skip_serializing_if = "Option::is_none")]
    operation: Option<&'a str>,
    #[serde(skip_serializing_if = "Option::is_none")]
    request_id: Option<&'a str>,
}
fn public_detail_value(details: serde_json::Value) -> Option<serde_json::Value> {
    details
        .as_object()
        .is_some_and(|fields| !fields.is_empty())
        .then_some(details)
}
fn summary_public(error: &ErrorSummary) -> serde_json::Value {
    serde_json::to_value(PublicError {
        kind: &error.kind,
        code: &error.code,
        message: &error.message,
        details: public_detail_value(
            base_details(&error.details, error.system.as_ref(), error.quota.as_ref()).into(),
        ),
        retryable: error.retryable,
        retry_after_ms: error.retry_after_ms,
        target: error.target.as_deref(),
        instance_id: error.instance_id.as_deref(),
        operation: error.operation.as_deref(),
        request_id: error.request_id.as_deref(),
    })
    .expect("public error contains only JSON-compatible fields")
}
impl Serialize for Error {
    fn serialize<S: serde::Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        PublicError {
            kind: self.kind.as_str(),
            code: self.code.as_str(),
            message: &self.message,
            details: public_detail_value(self.public_details()),
            retryable: self.retryable,
            retry_after_ms: self.retry_after_ms,
            target: self.target.as_deref(),
            instance_id: self.instance_id.as_deref(),
            operation: self.operation.as_deref(),
            request_id: self.request_id.as_deref(),
        }
        .serialize(serializer)
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.code.as_str())?;
        if !self.message.is_empty() {
            write!(f, ": {}", self.message)?;
        }
        Ok(())
    }
}

impl From<Error> for crate::wire_contract::Error {
    fn from(error: Error) -> Self {
        Self {
            kind: error.kind.as_str().into(),
            code: error.code.0.into_owned(),
            message: error.message,
            details: error.details,
            retryable: error.retryable,
            retry_after_ms: error.retry_after_ms,
            target: error.target,
            instance_id: error.instance_id,
            operation: error.operation,
            request_id: error.request_id,
            system: error.system,
            quota: error.quota,
            transfer: error.transfer,
            forward_cleanup: error.forward_cleanup,
        }
    }
}

impl From<&Error> for crate::wire_contract::Error {
    fn from(error: &Error) -> Self {
        error.clone().into()
    }
}

impl std::error::Error for Error {}

#[cfg(test)]
mod tests {
    use super::Error;
    use crate::generated::contract::ErrorKind;
    use crate::wire_contract::Error as WireError;

    fn wire_error(kind: &str, code: &str, details: serde_json::Value) -> WireError {
        WireError {
            kind: kind.to_string(),
            code: code.to_string(),
            message: "boom".to_string(),
            details: crate::id_tlv::extensions::Extensions::from_json_object(&details).unwrap(),
            retryable: true,
            retry_after_ms: Some(25),
            target: Some("builder".to_string()),
            instance_id: Some("instance".to_string()),
            operation: Some("exec_command".to_string()),
            request_id: Some("req_1".to_string()),
            system: None,
            quota: None,
            transfer: None,
            forward_cleanup: None,
        }
    }

    #[test]
    fn known_wire_errors_preserve_structured_fields() {
        let decoded = Error::from_wire(&wire_error(
            "invalid_input",
            "bad_request",
            serde_json::json!({"field": "x"}),
        ));
        assert_eq!(decoded.kind, ErrorKind::InvalidInput);
        assert_eq!(decoded.code.as_str(), "bad_request");
        assert_eq!(decoded.details.to_json(), serde_json::json!({"field": "x"}));
        assert!(decoded.retryable);
        assert_eq!(decoded.retry_after_ms, Some(25));
        assert_eq!(decoded.target.as_deref(), Some("builder"));
        assert_eq!(decoded.instance_id.as_deref(), Some("instance"));
        assert_eq!(decoded.operation.as_deref(), Some("exec_command"));
        assert_eq!(decoded.request_id.as_deref(), Some("req_1"));
    }

    #[test]
    fn unknown_wire_errors_preserve_the_wire_kind_and_opaque_code() {
        let decoded = Error::from_wire(&wire_error(
            "invalid_input",
            "mystery",
            serde_json::json!({"field": "x"}),
        ));
        assert_eq!(decoded.kind, ErrorKind::InvalidInput);
        assert_eq!(decoded.code.as_str(), "mystery");
        assert_eq!(decoded.details.to_json(), serde_json::json!({"field": "x"}));
        assert_eq!(decoded.operation.as_deref(), Some("exec_command"));
    }

    #[test]
    fn unknown_wire_errors_need_no_duplicate_detail() {
        let decoded = Error::from_wire(&wire_error(
            "invalid_input",
            "mystery",
            serde_json::Value::Null,
        ));
        assert_eq!(decoded.kind, ErrorKind::InvalidInput);
        assert_eq!(decoded.details.to_json(), serde_json::json!({}));
    }

    #[test]
    fn valid_wire_kind_is_authoritative_over_the_local_code_catalogue() {
        let decoded = Error::from_wire(&wire_error(
            "unavailable",
            "bad_request",
            serde_json::Value::Null,
        ));
        assert_eq!(decoded.kind, ErrorKind::Unavailable);
    }

    #[test]
    fn unknown_wire_kind_falls_back_to_the_known_code_catalogue() {
        let decoded = Error::from_wire(&wire_error(
            "future_kind",
            "bad_request",
            serde_json::Value::Null,
        ));
        assert_eq!(decoded.kind, ErrorKind::InvalidInput);
    }

    #[test]
    fn unknown_wire_kind_and_code_fall_back_to_internal() {
        let decoded = Error::from_wire(&wire_error(
            "future_kind",
            "future_code",
            serde_json::Value::Null,
        ));
        assert_eq!(decoded.kind, ErrorKind::Internal);
    }
}
