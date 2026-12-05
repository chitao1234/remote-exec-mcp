//! Structured mapping of OS I/O errors into domain errors.
//!
//! The `system_error` detail uses the stable `std::io::ErrorKind` name, with
//! `os_code` carrying the platform errno/WSA value. Callers that know the
//! endpoint also attach the `endpoint` field. Address-in-use additionally sets
//! `address_in_use` so callers do not have to parse the message.

use std::io::{Error as IoError, ErrorKind};

use crate::wire_contract::SystemContext;

use crate::error::Error;
use crate::id_tlv::extensions::ExtensionValue;
use crate::rpc::RpcErrorCode;

pub fn kind_name(kind: ErrorKind) -> &'static str {
    match kind {
        ErrorKind::NotFound => "not_found",
        ErrorKind::NotADirectory => "not_a_directory",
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
        ErrorKind::StorageFull => "storage_full",
        ErrorKind::ReadOnlyFilesystem => "read_only_filesystem",
        ErrorKind::Interrupted => "interrupted",
        ErrorKind::Unsupported => "unsupported",
        ErrorKind::UnexpectedEof => "unexpected_eof",
        ErrorKind::OutOfMemory => "out_of_memory",
        _ => "other",
    }
}

/// Capture native I/O facts while the original error is still available.
pub fn with_io(error: Error, endpoint: Option<&str>, cause: &IoError) -> Error {
    let native = std::iter::successors(Some(cause as &dyn std::error::Error), |error| {
        error.source()
    })
    .filter_map(|error| error.downcast_ref::<IoError>())
    .find_map(IoError::raw_os_error);
    let mut error = error.with_system(SystemContext {
        kind: kind_name(cause.kind()).into(),
        os_code: native,
        endpoint: endpoint.map(str::to_owned),
    });
    if error.details.get("native_message").is_none() {
        error
            .details
            .insert("native_message", ExtensionValue::string(cause.to_string()));
    }
    if cfg!(unix) && native.is_some() {
        error.with_extension("native_error_domain", ExtensionValue::string("errno"))
    } else {
        error
    }
}

fn failure(code: RpcErrorCode, operation: &str, endpoint: &str, error: &IoError) -> Error {
    with_io(
        Error::new(code, "").with_operation(operation),
        Some(endpoint),
        error,
    )
}

pub fn bind_error(endpoint: &str, error: &IoError) -> Error {
    failure(
        if error.kind() == ErrorKind::AddrInUse {
            RpcErrorCode::PortInUse
        } else {
            RpcErrorCode::PortBindFailed
        },
        "bind",
        endpoint,
        error,
    )
}

pub fn resolve_error(endpoint: &str, error: &IoError) -> Error {
    let code = if error.kind() == ErrorKind::InvalidInput {
        RpcErrorCode::InvalidEndpoint
    } else {
        RpcErrorCode::UnknownEndpoint
    };
    failure(code, "resolve", endpoint, error)
}

pub fn no_addresses_error(endpoint: &str) -> Error {
    failure(
        RpcErrorCode::UnknownEndpoint,
        "resolve",
        endpoint,
        &IoError::from(ErrorKind::NotFound),
    )
}

pub fn connect_error(endpoint: &str, error: &IoError) -> Error {
    failure(RpcErrorCode::PortConnectFailed, "connect", endpoint, error)
}

pub fn accept_error(endpoint: &str, error: &IoError) -> Error {
    failure(RpcErrorCode::PortAcceptFailed, "accept", endpoint, error)
}

pub fn read_error(endpoint: &str, error: &IoError) -> Error {
    failure(RpcErrorCode::PortReadFailed, "read", endpoint, error)
}

pub fn write_error(endpoint: &str, error: &IoError) -> Error {
    failure(RpcErrorCode::PortWriteFailed, "write", endpoint, error)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn io_context_keeps_the_native_diagnostic_alongside_typed_fields() {
        let cause = IoError::other("native backend rejected descriptor 17 at offset 4096");
        let error = with_io(
            Error::new(RpcErrorCode::FileReadFailed, "reading selected range"),
            None,
            &cause,
        );
        assert_eq!(error.message, "reading selected range");
        assert_eq!(error.system.as_ref().unwrap().kind, "other");
        assert_eq!(
            error
                .details
                .get("native_message")
                .and_then(ExtensionValue::as_str),
            Some(cause.to_string().as_str())
        );
    }

    #[test]
    fn io_error_kind_names_are_stable() {
        for (kind, name) in [
            (ErrorKind::NotFound, "not_found"),
            (ErrorKind::NotADirectory, "not_a_directory"),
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
            (ErrorKind::StorageFull, "storage_full"),
            (ErrorKind::ReadOnlyFilesystem, "read_only_filesystem"),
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
