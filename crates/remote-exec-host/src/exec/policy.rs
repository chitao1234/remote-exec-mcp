use std::sync::Arc;

use remote_exec_proto::rpc::RpcErrorCode;

use crate::{
    AppState, HostRpcError, host_path,
    sandbox::{SandboxAccess, SandboxError},
};

pub fn resolve_workdir_for_operation(
    state: &Arc<AppState>,
    workdir: Option<&str>,
) -> anyhow::Result<host_path::ResolvedHostPath> {
    Ok(crate::path_authority::PathAuthority::for_state(state).resolve_workdir(workdir)?)
}

pub fn ensure_resolved_sandbox_access(
    state: &Arc<AppState>,
    access: SandboxAccess,
    path: &host_path::ResolvedHostPath,
) -> Result<(), SandboxError> {
    crate::path_authority::PathAuthority::for_state(state).authorize(access, path)
}

pub fn internal_error(err: anyhow::Error) -> HostRpcError {
    let message = format!("{err:#}");
    tracing::error!(error = %message, "daemon internal error");
    crate::error::internal(RpcErrorCode::Internal, message)
}
