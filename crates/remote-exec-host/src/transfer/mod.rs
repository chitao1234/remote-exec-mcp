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
    let facts = err.facts();
    match err {
        SandboxError::NotAbsolute { .. } => {
            let mut error =
                TransferError::path_not_absolute(format!("{label} `{raw_path}` is not absolute"));
            for (name, fact) in facts {
                error = error.with_fact(name, fact);
            }
            error
        }
        err => {
            let mut error = TransferError::sandbox_denied(err.to_string());
            for (name, fact) in facts {
                error = error.with_fact(name, fact);
            }
            error
        }
    }
}
