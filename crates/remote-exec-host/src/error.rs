use std::fmt;

use remote_exec_proto::error::Error;
use remote_exec_proto::id_tlv::extensions::{ExtensionValue, Extensions};
use remote_exec_proto::rpc::RpcErrorCode;

#[derive(Debug)]
struct IoContext {
    operation: String,
    source: std::io::Error,
}

impl fmt::Display for IoContext {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(formatter, "{}: {}", self.operation, self.source)
    }
}

impl std::error::Error for IoContext {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        Some(&self.source)
    }
}

/// Add a filesystem operation without erasing its kind or native error source.
pub(crate) fn io_context(error: std::io::Error, operation: impl Into<String>) -> std::io::Error {
    std::io::Error::new(
        error.kind(),
        IoContext {
            operation: operation.into(),
            source: error,
        },
    )
}

pub type HostRpcError = Error;

pub(crate) fn logged_bad_request(code: RpcErrorCode, message: impl Into<String>) -> HostRpcError {
    let message = message.into();
    tracing::warn!(code = code.wire_value(), %message, "daemon request rejected");
    HostRpcError::new(code, message)
}

pub(crate) fn internal(code: RpcErrorCode, message: impl Into<String>) -> HostRpcError {
    HostRpcError::internal(code, message)
}

macro_rules! define_domain_error {
    (
        $error:ident,
        $kind:ident,
        $internal_log:literal,
        {
            $($ctor:ident => $variant:ident => $code:expr),+ $(,)?
        }
    ) => {
        #[derive(Debug, Clone, Copy, PartialEq, Eq)]
        pub enum $kind {
            $($variant,)+
        }

        #[derive(Debug)]
        pub struct $error {
            kind: $kind,
            message: String,
            details: Extensions,
            io: Option<std::io::Error>,
        }

        impl $error {
            $(
                pub fn $ctor(message: impl Into<String>) -> Self {
                    Self::new($kind::$variant, message)
                }
            )+

            pub fn code(&self) -> RpcErrorCode {
                match self.kind {
                    $($kind::$variant => $code,)+
                }
            }

            pub fn with_context(mut self, context: impl std::fmt::Display) -> Self {
                self.message = format!("{context}: {}", self.message);
                self
            }

            pub fn with_fact(mut self, name: &str, value: ExtensionValue) -> Self {
                self.details.insert(name, value);
                self
            }

            pub fn with_io(mut self, error: std::io::Error) -> Self {
                self.io = Some(error);
                self
            }

            fn into_host_rpc_error(self) -> HostRpcError {
                let kind = self.kind;
                let code = self.code();
                let message = self.message;
                let details = self.details;
                let io = self.io;
                let mut error = if kind == $kind::Internal {
                    tracing::error!(
                        code = code.wire_value(),
                        %message,
                        details = ?details,
                        native_io = ?io,
                        $internal_log
                    );
                    internal(code, message)
                } else {
                    tracing::warn!(
                        code = code.wire_value(),
                        %message,
                        details = ?details,
                        native_io = ?io,
                        "daemon request rejected"
                    );
                    HostRpcError::new(code, message)
                };
                error.details = details;
                if let Some(cause) = io {
                    error = remote_exec_proto::system_error::with_io(error, None, &cause);
                }
                error
            }

            fn new(kind: $kind, message: impl Into<String>) -> Self {
                Self {
                    kind,
                    message: message.into(),
                    details: Extensions::new(),
                    io: None,
                }
            }
        }

        impl fmt::Display for $error {
            fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
                f.write_str(&self.message)
            }
        }

        impl std::error::Error for $error {}

        impl From<$error> for HostRpcError {
            fn from(value: $error) -> Self {
                value.into_host_rpc_error()
            }
        }
    };
}

define_domain_error!(
    TransferError,
    TransferErrorKind,
    "daemon internal transfer error",
    {
        sandbox_denied => SandboxDenied => RpcErrorCode::SandboxDenied,
        invalid_sequence => InvalidSequence => RpcErrorCode::BadRequest,
        path_not_absolute => PathNotAbsolute => RpcErrorCode::TransferPathNotAbsolute,
        destination_exists => DestinationExists => RpcErrorCode::TransferDestinationExists,
        parent_missing => ParentMissing => RpcErrorCode::TransferParentMissing,
        destination_unsupported => DestinationUnsupported => RpcErrorCode::TransferDestinationUnsupported,
        compression_unsupported => CompressionUnsupported => RpcErrorCode::TransferCompressionUnsupported,
        source_unsupported => SourceUnsupported => RpcErrorCode::TransferSourceUnsupported,
        source_missing => SourceMissing => RpcErrorCode::TransferSourceMissing,
        limit_exceeded => LimitExceeded => RpcErrorCode::TransferLimitExceeded,
        failed => Failed => RpcErrorCode::TransferFailed,
        internal => Internal => RpcErrorCode::Internal,
    }
);

define_domain_error!(
    ImageError,
    ImageErrorKind,
    "daemon internal image error",
    {
        sandbox_denied => SandboxDenied => RpcErrorCode::SandboxDenied,
        invalid_detail => InvalidDetail => RpcErrorCode::InvalidDetail,
        missing => Missing => RpcErrorCode::ImageMissing,
        not_file => NotFile => RpcErrorCode::ImageNotFile,
        decode_failed => DecodeFailed => RpcErrorCode::ImageDecodeFailed,
        limit_exceeded => LimitExceeded => RpcErrorCode::ImageLimitExceeded,
        internal => Internal => RpcErrorCode::Internal,
    }
);

define_domain_error!(
    PatchError,
    PatchErrorKind,
    "daemon internal patch error",
    {
        sandbox_denied => SandboxDenied => RpcErrorCode::SandboxDenied,
        failed => Failed => RpcErrorCode::PatchFailed,
        limit_exceeded => LimitExceeded => RpcErrorCode::PatchLimitExceeded,
        internal => Internal => RpcErrorCode::Internal,
    }
);

define_domain_error!(
    FileError,
    FileErrorKind,
    "daemon internal file tool error",
    {
        invalid_request => InvalidRequest => RpcErrorCode::BadRequest,
        sandbox_denied => SandboxDenied => RpcErrorCode::SandboxDenied,
        missing => Missing => RpcErrorCode::FileMissing,
        not_file => NotFile => RpcErrorCode::FileNotFile,
        decode_failed => DecodeFailed => RpcErrorCode::FileDecodeFailed,
        too_large => TooLarge => RpcErrorCode::FileTooLarge,
        old_string_not_found => OldStringNotFound => RpcErrorCode::FileOldStringNotFound,
        old_string_ambiguous => OldStringAmbiguous => RpcErrorCode::FileOldStringAmbiguous,
        read_failed => ReadFailed => RpcErrorCode::FileReadFailed,
        write_failed => WriteFailed => RpcErrorCode::FileWriteFailed,
        internal => Internal => RpcErrorCode::Internal,
    }
);

impl PatchError {
    pub(crate) fn hunk_mismatch(reason: &str, hunk: usize) -> Self {
        let mut failure = Self::failed("patch hunk did not match the target file");
        failure
            .details
            .insert("reason", ExtensionValue::string(reason));
        failure
            .details
            .insert("hunk", ExtensionValue::uint(hunk as u64));
        failure
    }

    pub(crate) fn at_path(mut self, path: &std::path::Path) -> Self {
        self.details
            .insert("path", ExtensionValue::string(path.to_string_lossy()));
        self
    }
}

impl TransferError {
    pub(crate) fn limit(resource: &'static str) -> Self {
        Self::limit_exceeded("").with_fact("limit_resource", ExtensionValue::string(resource))
    }
}

impl From<crate::text_file::TextFileError> for PatchError {
    fn from(value: crate::text_file::TextFileError) -> Self {
        Self::failed(value.to_string())
    }
}

impl From<crate::sandbox::SandboxError> for PatchError {
    fn from(value: crate::sandbox::SandboxError) -> Self {
        let mut error = Self::sandbox_denied(value.to_string());
        for (name, fact) in value.facts() {
            error = error.with_fact(name, fact);
        }
        error
    }
}

impl From<crate::sandbox::SandboxError> for FileError {
    fn from(value: crate::sandbox::SandboxError) -> Self {
        let mut error = Self::sandbox_denied(value.to_string());
        for (name, fact) in value.facts() {
            error = error.with_fact(name, fact);
        }
        error
    }
}

impl From<crate::sandbox::SandboxError> for ImageError {
    fn from(value: crate::sandbox::SandboxError) -> Self {
        let mut error = Self::sandbox_denied(value.to_string());
        for (name, fact) in value.facts() {
            error = error.with_fact(name, fact);
        }
        error
    }
}

impl From<std::io::Error> for PatchError {
    fn from(value: std::io::Error) -> Self {
        match value.kind() {
            std::io::ErrorKind::NotFound
            | std::io::ErrorKind::NotADirectory
            | std::io::ErrorKind::IsADirectory
            | std::io::ErrorKind::InvalidInput
            | std::io::ErrorKind::AlreadyExists => Self::failed(value.to_string()).with_io(value),
            _ => Self::internal(value.to_string()).with_io(value),
        }
    }
}

impl From<std::string::FromUtf8Error> for PatchError {
    fn from(value: std::string::FromUtf8Error) -> Self {
        Self::failed(value.to_string())
    }
}

#[cfg(test)]
mod tests {
    use remote_exec_proto::generated::contract::ErrorKind;

    use super::{FileError, HostRpcError, ImageError, PatchError, TransferError};

    #[test]
    fn transfer_internal_maps_to_internal_error() {
        let err: HostRpcError = TransferError::internal("transfer boom").into();
        assert_eq!(err.kind, ErrorKind::Internal);
        assert_eq!(err.code.as_str(), "internal_error");
        assert_eq!(err.message, "transfer boom");
    }

    #[test]
    fn image_internal_maps_to_internal_error() {
        let err: HostRpcError = ImageError::internal("image boom").into();
        assert_eq!(err.kind, ErrorKind::Internal);
        assert_eq!(err.code.as_str(), "internal_error");
        assert_eq!(err.message, "image boom");
    }

    #[test]
    fn image_decode_failed_maps_to_invalid_input() {
        let err: HostRpcError = ImageError::decode_failed("bad image bytes").into();
        assert_eq!(err.kind, ErrorKind::InvalidInput);
        assert_eq!(err.code.as_str(), "image_decode_failed");
        assert_eq!(err.message, "bad image bytes");
    }

    #[test]
    fn patch_failed_maps_to_invalid_input() {
        let err: HostRpcError = PatchError::failed("patch boom").into();
        assert_eq!(err.kind, ErrorKind::InvalidInput);
        assert_eq!(err.code.as_str(), "patch_failed");
        assert_eq!(err.message, "patch boom");
    }

    #[test]
    fn file_decode_failed_maps_to_invalid_input() {
        let err: HostRpcError = FileError::decode_failed("not text").into();
        assert_eq!(err.kind, ErrorKind::InvalidInput);
        assert_eq!(err.code.as_str(), "file_decode_failed");
        assert_eq!(err.message, "not text");
    }
}

#[cfg(test)]
mod io_context_tests {
    #[test]
    fn keeps_kind_and_native_error_source() {
        let directory = tempfile::tempdir().unwrap();
        let original = std::fs::File::open(directory.path().join("absent")).unwrap_err();
        let code = original.raw_os_error();
        let wrapped = super::io_context(original, "opening replay test path");
        assert_eq!(wrapped.kind(), std::io::ErrorKind::NotFound);
        assert!(wrapped.to_string().contains("opening replay test path"));
        let mut source = std::error::Error::source(&wrapped);
        let mut found = false;
        while let Some(error) = source {
            if error
                .downcast_ref::<std::io::Error>()
                .is_some_and(|error| error.raw_os_error() == code)
            {
                found = true;
            }
            source = error.source();
        }
        assert!(
            found,
            "native failure must remain reachable in the source chain"
        );
    }
}
