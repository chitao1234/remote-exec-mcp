pub(crate) mod exclude;
pub(crate) mod path;
pub mod stream;

use crate::error::TransferError;
use crate::sandbox::SandboxError;

pub(crate) fn transfer_error_from_sandbox_error(
    label: &str,
    raw_path: &str,
    err: SandboxError,
) -> TransferError {
    match err {
        SandboxError::NotAbsolute { .. } => {
            TransferError::path_not_absolute(format!("{label} `{raw_path}` is not absolute"))
        }
        err => TransferError::sandbox_denied(err.to_string()),
    }
}
