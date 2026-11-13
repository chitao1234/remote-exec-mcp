//! Structured mapping of OS I/O errors into domain errors.
//!
//! The `system_error` detail uses the stable `std::io::ErrorKind` name, with
//! `os_code` carrying the platform errno/WSA value. Callers that know the
//! endpoint also attach the `endpoint` field. Address-in-use additionally sets
//! `address_in_use` so callers do not have to parse the message.

use std::io::{Error as IoError, ErrorKind};

use serde_json::{Map, Value, json};

use crate::error::Error;
use crate::rpc::RpcErrorCode;

pub fn kind_name(kind: ErrorKind) -> &'static str {
    match kind {
        ErrorKind::NotFound => "not_found",
        ErrorKind::PermissionDenied => "permission_denied",
        ErrorKind::ConnectionRefused => "connection_refused",
        ErrorKind::ConnectionReset => "connection_reset",
        ErrorKind::ConnectionAborted => "connection_aborted",
        ErrorKind::NotConnected => "not_connected",
        ErrorKind::AddrInUse => "address_in_use",
        ErrorKind::AddrNotAvailable => "address_not_available",
        ErrorKind::BrokenPipe => "broken_pipe",
        ErrorKind::AlreadyExists => "already_exists",
        ErrorKind::WouldBlock => "would_block",
        ErrorKind::InvalidInput => "invalid_input",
        ErrorKind::InvalidData => "invalid_data",
        ErrorKind::TimedOut => "timed_out",
        ErrorKind::WriteZero => "write_zero",
        ErrorKind::Interrupted => "interrupted",
        ErrorKind::Unsupported => "unsupported",
        ErrorKind::UnexpectedEof => "unexpected_eof",
        ErrorKind::OutOfMemory => "out_of_memory",
        _ => "other",
    }
}

pub fn details(endpoint: Option<&str>, error: &IoError) -> Value {
    let mut details = Map::new();
    details.insert("system_error".to_string(), json!(kind_name(error.kind())));
    if let Some(code) = error.raw_os_error() {
        details.insert("os_code".to_string(), json!(code));
    }
    if let Some(endpoint) = endpoint {
        details.insert("endpoint".to_string(), json!(endpoint));
    }
    Value::Object(details)
}

fn failure(code: RpcErrorCode, message: String, details: Value) -> Error {
    Error::new(code, message).with_details(details)
}

pub fn bind_error(endpoint: &str, error: &IoError) -> Error {
    let message = format!("opening listener on `{endpoint}`: {error}");
    if error.kind() == ErrorKind::AddrInUse {
        let mut details = details(Some(endpoint), error);
        if let Value::Object(object) = &mut details {
            object.insert("address_in_use".to_string(), json!(endpoint));
        }
        return failure(RpcErrorCode::PortInUse, message, details);
    }
    failure(
        RpcErrorCode::PortBindFailed,
        message,
        details(Some(endpoint), error),
    )
}

pub fn resolve_error(endpoint: &str, error: &IoError) -> Error {
    let code = if error.kind() == ErrorKind::InvalidInput {
        RpcErrorCode::InvalidEndpoint
    } else {
        RpcErrorCode::UnknownEndpoint
    };
    failure(
        code,
        format!("resolving endpoint `{endpoint}`: {error}"),
        details(Some(endpoint), error),
    )
}

pub fn no_addresses_error(endpoint: &str) -> Error {
    failure(
        RpcErrorCode::UnknownEndpoint,
        format!("endpoint `{endpoint}` did not resolve"),
        details(Some(endpoint), &IoError::from(ErrorKind::NotFound)),
    )
}

pub fn connect_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        RpcErrorCode::PortConnectFailed,
        format!("connecting to `{endpoint}`: {error}"),
        details(Some(endpoint), error),
    )
}

pub fn accept_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        RpcErrorCode::PortAcceptFailed,
        format!("accepting on `{endpoint}`: {error}"),
        details(Some(endpoint), error),
    )
}

pub fn read_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        RpcErrorCode::PortReadFailed,
        format!("reading from `{endpoint}`: {error}"),
        details(Some(endpoint), error),
    )
}

pub fn write_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        RpcErrorCode::PortWriteFailed,
        format!("writing to `{endpoint}`: {error}"),
        details(Some(endpoint), error),
    )
}
