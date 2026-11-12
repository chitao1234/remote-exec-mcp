//! Runtime facts the streaming transfer needs.
//!
//! Kept separate from [`crate::AppState`] so the broker-host endpoint can run
//! the same host transfer code in-process.

use std::path::PathBuf;

use remote_exec_proto::transfer::TransferLimits;

use crate::sandbox::CompiledFilesystemSandbox;

use crate::AppState;

#[derive(Clone)]
pub struct TransferContext {
    pub daemon_id: String,
    pub daemon_instance_id: String,
    pub windows_posix_root: Option<PathBuf>,
    pub sandbox: Option<CompiledFilesystemSandbox>,
    pub limits: TransferLimits,
    pub supports_compression: bool,
}

impl TransferContext {
    pub fn from_state(state: &AppState) -> Self {
        Self {
            daemon_id: state.config.daemon_id.clone(),
            daemon_instance_id: state.daemon_instance_id().to_string(),
            windows_posix_root: state.config.windows_posix_root.clone(),
            sandbox: state.sandbox.clone(),
            limits: state.config.transfer_limits,
            supports_compression: state.supports_transfer_compression(),
        }
    }
}
