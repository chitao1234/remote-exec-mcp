use std::fmt;

use remote_exec_proto::error::Error;
use remote_exec_proto::rpc::RpcErrorCode;

pub type HostRpcError = Error;

pub(crate) fn bad_request(code: RpcErrorCode, message: impl Into<String>) -> HostRpcError {
    HostRpcError::new(code, message)
}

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

            fn into_host_rpc_error(self) -> HostRpcError {
                let code = self.code();
                let message = self.message;
                if self.kind == $kind::Internal {
                    tracing::error!(code = code.wire_value(), %message, $internal_log);
                    internal(code, message)
                } else {
                    tracing::warn!(code = code.wire_value(), %message, "daemon request rejected");
                    HostRpcError::new(code, message)
                }
            }

            fn new(kind: $kind, message: impl Into<String>) -> Self {
                Self {
                    kind,
                    message: message.into(),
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

impl From<crate::text_file::TextFileError> for PatchError {
    fn from(value: crate::text_file::TextFileError) -> Self {
        Self::failed(value.to_string())
    }
}

impl From<crate::sandbox::SandboxError> for PatchError {
    fn from(value: crate::sandbox::SandboxError) -> Self {
        Self::sandbox_denied(value.to_string())
    }
}

impl From<crate::sandbox::SandboxError> for FileError {
    fn from(value: crate::sandbox::SandboxError) -> Self {
        Self::sandbox_denied(value.to_string())
    }
}

impl From<crate::sandbox::SandboxError> for ImageError {
    fn from(value: crate::sandbox::SandboxError) -> Self {
        Self::sandbox_denied(value.to_string())
    }
}

impl From<std::io::Error> for PatchError {
    fn from(value: std::io::Error) -> Self {
        match value.kind() {
            std::io::ErrorKind::NotFound
            | std::io::ErrorKind::NotADirectory
            | std::io::ErrorKind::IsADirectory
            | std::io::ErrorKind::InvalidInput
            | std::io::ErrorKind::AlreadyExists => Self::failed(value.to_string()),
            _ => Self::internal(value.to_string()),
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
    use remote_exec_proto::rpc::RpcErrorCode;

    use super::{FileError, HostRpcError, ImageError, PatchError, TransferError};

    #[test]
    fn transfer_internal_maps_to_internal_error_server_response() {
        let err: HostRpcError = TransferError::internal("transfer boom").into();
        assert_eq!(err.kind, ErrorKind::Internal);
        assert_eq!(err.code.as_str(), "internal_error");
        assert_eq!(err.message, "transfer boom");
        assert_eq!(err.status(), 500);
    }

    #[test]
    fn image_internal_maps_to_internal_error_server_response() {
        let err: HostRpcError = ImageError::internal("image boom").into();
        assert_eq!(err.kind, ErrorKind::Internal);
        assert_eq!(err.code.as_str(), "internal_error");
        assert_eq!(err.message, "image boom");
        assert_eq!(err.status(), 500);
    }

    #[test]
    fn image_decode_failed_stays_a_client_error() {
        let err: HostRpcError = ImageError::decode_failed("bad image bytes").into();
        assert_eq!(err.kind, ErrorKind::InvalidInput);
        assert_eq!(err.code.as_str(), "image_decode_failed");
        assert_eq!(err.message, "bad image bytes");
        assert_eq!(err.status(), 400);
    }

    #[test]
    fn patch_failed_stays_a_client_error() {
        let err: HostRpcError = PatchError::failed("patch boom").into();
        assert_eq!(err.kind, ErrorKind::InvalidInput);
        assert_eq!(err.code.as_str(), "patch_failed");
        assert_eq!(err.message, "patch boom");
        assert_eq!(err.status(), 400);
    }

    #[test]
    fn file_decode_failed_stays_a_client_error() {
        let err: HostRpcError = FileError::decode_failed("not text").into();
        assert_eq!(err.kind, ErrorKind::InvalidInput);
        assert_eq!(err.code.as_str(), "file_decode_failed");
        assert_eq!(err.message, "not text");
        assert_eq!(err.status(), 400);
    }

    #[test]
    fn error_kind_drives_status() {
        let internal = HostRpcError::internal(RpcErrorCode::Internal, "boom");
        let denied = HostRpcError::new(RpcErrorCode::SandboxDenied, "no");
        assert_eq!(internal.status(), 500);
        assert_eq!(denied.status(), 403);
    }
}
