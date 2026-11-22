//! Structured mapping of OS I/O errors into domain errors.
//!
//! The `system_error` detail uses the stable `std::io::ErrorKind` name, with
//! `os_code` carrying the platform errno/WSA value. Callers that know the
//! endpoint also attach the `endpoint` field. Address-in-use additionally sets
//! `address_in_use` so callers do not have to parse the message.

use std::io::{Error as IoError, ErrorKind};

use crate::wire_contract::SystemContext;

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

fn context(endpoint: Option<&str>, error: &IoError) -> SystemContext {
    SystemContext {
        kind: kind_name(error.kind()).into(),
        os_code: error.raw_os_error(),
        endpoint: endpoint.map(str::to_owned),
    }
}
fn failure(code: RpcErrorCode, message: String, context: SystemContext) -> Error {
    Error::new(code, message).with_system(context)
}
pub fn bind_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        if error.kind() == ErrorKind::AddrInUse {
            RpcErrorCode::PortInUse
        } else {
            RpcErrorCode::PortBindFailed
        },
        format!("opening listener on `{endpoint}`: {error}"),
        context(Some(endpoint), error),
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
        context(Some(endpoint), error),
    )
}

pub fn no_addresses_error(endpoint: &str) -> Error {
    failure(
        RpcErrorCode::UnknownEndpoint,
        format!("endpoint `{endpoint}` did not resolve"),
        context(Some(endpoint), &IoError::from(ErrorKind::NotFound)),
    )
}

pub fn connect_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        RpcErrorCode::PortConnectFailed,
        format!("connecting to `{endpoint}`: {error}"),
        context(Some(endpoint), error),
    )
}

pub fn accept_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        RpcErrorCode::PortAcceptFailed,
        format!("accepting on `{endpoint}`: {error}"),
        context(Some(endpoint), error),
    )
}

pub fn read_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        RpcErrorCode::PortReadFailed,
        format!("reading from `{endpoint}`: {error}"),
        context(Some(endpoint), error),
    )
}

pub fn write_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        RpcErrorCode::PortWriteFailed,
        format!("writing to `{endpoint}`: {error}"),
        context(Some(endpoint), error),
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn io_error_kind_names_are_stable() {
        for (kind, name) in [
            (ErrorKind::NotFound, "not_found"),
            (ErrorKind::PermissionDenied, "permission_denied"),
            (ErrorKind::ConnectionRefused, "connection_refused"),
            (ErrorKind::ConnectionReset, "connection_reset"),
            (ErrorKind::ConnectionAborted, "connection_aborted"),
            (ErrorKind::NotConnected, "not_connected"),
            (ErrorKind::AddrInUse, "address_in_use"),
            (ErrorKind::AddrNotAvailable, "address_not_available"),
            (ErrorKind::BrokenPipe, "broken_pipe"),
            (ErrorKind::AlreadyExists, "already_exists"),
            (ErrorKind::WouldBlock, "would_block"),
            (ErrorKind::InvalidInput, "invalid_input"),
            (ErrorKind::InvalidData, "invalid_data"),
            (ErrorKind::TimedOut, "timed_out"),
            (ErrorKind::WriteZero, "write_zero"),
            (ErrorKind::Interrupted, "interrupted"),
            (ErrorKind::Unsupported, "unsupported"),
            (ErrorKind::UnexpectedEof, "unexpected_eof"),
            (ErrorKind::OutOfMemory, "out_of_memory"),
            (ErrorKind::Other, "other"),
        ] {
            assert_eq!(kind_name(kind), name, "{kind:?}");
        }
    }

    #[test]
    fn forwarding_errors_preserve_the_code_and_system_context() {
        let endpoint = "[::1]:1234";
        let in_use = IoError::from(ErrorKind::AddrInUse);
        let invalid = IoError::from(ErrorKind::InvalidInput);
        let temp = tempfile::tempdir().unwrap();
        let missing = std::fs::metadata(temp.path().join("missing")).unwrap_err();
        let raw_code = missing
            .raw_os_error()
            .expect("filesystem supplied an OS error");

        for (error, code, kind, os_code) in [
            (
                bind_error(endpoint, &in_use),
                "port_in_use",
                "address_in_use",
                None,
            ),
            (
                bind_error(endpoint, &missing),
                "port_bind_failed",
                "not_found",
                Some(raw_code),
            ),
            (
                resolve_error(endpoint, &invalid),
                "invalid_endpoint",
                "invalid_input",
                None,
            ),
            (
                resolve_error(endpoint, &missing),
                "unknown_endpoint",
                "not_found",
                Some(raw_code),
            ),
            (
                no_addresses_error(endpoint),
                "unknown_endpoint",
                "not_found",
                None,
            ),
            (
                connect_error(endpoint, &missing),
                "port_connect_failed",
                "not_found",
                Some(raw_code),
            ),
            (
                accept_error(endpoint, &missing),
                "port_accept_failed",
                "not_found",
                Some(raw_code),
            ),
            (
                read_error(endpoint, &missing),
                "port_read_failed",
                "not_found",
                Some(raw_code),
            ),
            (
                write_error(endpoint, &missing),
                "port_write_failed",
                "not_found",
                Some(raw_code),
            ),
        ] {
            assert_eq!(error.code.as_str(), code);
            let system = error.system.expect("structured system error");
            assert_eq!(system.kind, kind, "{code}");
            assert_eq!(system.endpoint.as_deref(), Some(endpoint), "{code}");
            assert_eq!(system.os_code, os_code, "{code}");
        }
    }
}
