use std::sync::Arc;
use std::time::Duration;

use remote_exec_proto::rpc::{
    ExecControlResponse, ExecStartRequest, ExecWarning, ExecWriteRequest, RpcErrorCode,
};
use remote_exec_proto::wire_contract::ExecTerminateResponse;

use crate::{AppState, HostRpcError, error::logged_bad_request, sandbox::SandboxAccess};

use super::{
    policy::{ensure_resolved_sandbox_access, internal_error, resolve_workdir_for_operation},
    session, shell,
    store::{SessionLease, SessionLockError},
};

const EXEC_WRITE_SESSION_LOCK_TIMEOUT: Duration = Duration::from_secs(5);

pub async fn exec_start_local(
    state: Arc<AppState>,
    req: ExecStartRequest,
) -> Result<ExecControlResponse, HostRpcError> {
    exec_start_local_for_owner(state, req, "local").await
}

pub async fn exec_start_local_for_owner(
    state: Arc<AppState>,
    req: ExecStartRequest,
    owner: &str,
) -> Result<ExecControlResponse, HostRpcError> {
    let prepared = prepare_exec_start(&state, &req)?;
    let (response, _creation) = exec_start_prepared_local_for_owner(state, prepared, owner).await?;
    Ok(response)
}

/// The creator owns the returned interest across publication and takeover.
pub async fn exec_start_prepared_local_for_owner(
    state: Arc<AppState>,
    prepared: PreparedExecStart,
    owner: &str,
) -> Result<(ExecControlResponse, session::SessionCreationInterest), HostRpcError> {
    let reservation = state.sessions.reserve_slot(owner).await.map_err(|_| {
        HostRpcError::new(
            RpcErrorCode::ExecSessionLimitExceeded,
            "exec session limit reached",
        )
        .with_details(serde_json::json!({"limit": "daemon", "resource": "sessions"}))
    })?;
    let daemon_session_id = crate::ids::new_exec_session_id();
    let session = session::spawn_with_windows_pty_backend_override(
        &prepared.command,
        &prepared.cwd,
        prepared.tty,
        state.windows_pty_backend_override,
        &prepared.process_environment,
        &state.replay_root,
        &daemon_session_id,
    )
    .map_err(internal_error)?;
    let creation = session.output_handle().creation_interest();

    let insert = state
        .sessions
        .insert_reserved(daemon_session_id.clone(), session, reservation)
        .await
        .map_err(|_| {
            HostRpcError::new(
                RpcErrorCode::ExecSessionLimitExceeded,
                "exec session limit reached",
            )
        })?;
    let warnings = if insert.crossed_warning_threshold {
        vec![ExecWarning::session_limit_approaching(
            &state.config.target,
            insert.warning_threshold,
        )]
    } else {
        Vec::new()
    };
    Ok((
        ExecControlResponse {
            daemon_session_id,
            daemon_instance_id: state.daemon_instance_id.clone(),
            warnings,
        },
        creation,
    ))
}

pub async fn exec_write_local(
    state: Arc<AppState>,
    req: ExecWriteRequest,
) -> Result<ExecControlResponse, HostRpcError> {
    if !state.config.allow_exec {
        return Err(logged_bad_request(
            RpcErrorCode::ExecDisabled,
            "command execution is disabled by daemon config",
        ));
    }
    let daemon_session_id = req.daemon_session_id.clone();
    tracing::info!(
        target = %state.config.target,
        daemon_session_id = %daemon_session_id,
        chars_len = req.chars.len(),
        empty_poll = req.chars.is_empty(),
        "exec_write received"
    );
    let output = state
        .sessions
        .output(&daemon_session_id)
        .await
        .ok_or_else(|| {
            logged_bad_request(RpcErrorCode::UnknownSession, "Unknown daemon session")
        })?;
    let permit = state
        .sessions
        .reserve_control(&daemon_session_id)
        .await
        .map_err(|error| match error {
            SessionLockError::UnknownSession => {
                logged_bad_request(RpcErrorCode::UnknownSession, "Unknown daemon session")
            }
            SessionLockError::TimedOut => {
                logged_bad_request(RpcErrorCode::DaemonBusy, "session control queue is full")
            }
        })?;
    let cancel = tokio_util::sync::CancellationToken::new();
    let _interest = cancel.clone().drop_guard();
    let deadline = tokio::time::Instant::now() + EXEC_WRITE_SESSION_LOCK_TIMEOUT;
    let sessions = state.sessions.clone();
    let instance = state.daemon_instance_id.clone();
    let (done, result) = tokio::sync::oneshot::channel();
    state.background_tasks.spawn("exec-stdin-control", async move {
        let _permit = permit;
        let work = async {
            let preparing = prepare_exec_write_session(&sessions, &req);
            let mut session = tokio::select! {
                biased;
                _ = cancel.cancelled() => return Err(logged_bad_request(RpcErrorCode::RequestTimeout, "session control request was cancelled before execution")),
                _ = output.control_cancelled() => return Err(logged_bad_request(RpcErrorCode::UnknownSession, "session is stopping")),
                result = tokio::time::timeout_at(deadline, preparing) => match result {
                    Ok(result) => result?,
                    Err(_) => return Err(logged_bad_request(RpcErrorCode::ExecSessionLockTimeout, "session control queue deadline expired")),
                },
            };
            let writing = session.write_until(&req.chars, deadline);
            tokio::pin!(writing);
            let result = tokio::select! {
                biased;
                _ = cancel.cancelled() => {
                    let _ = output.stop_process().await;
                    let _ = writing.await;
                    Err(anyhow::anyhow!("session control request was cancelled"))
                },
                result = &mut writing => result,
            };
            if let Err(error) = result {
                let _ = output.stop_process().await;
                return Err(logged_bad_request(
                    if error.to_string().contains("timed out") { RpcErrorCode::StdinWriteTimeout } else { RpcErrorCode::RequestTimeout },
                    error.to_string(),
                ));
            }
            Ok(ExecControlResponse { daemon_session_id, daemon_instance_id: instance, warnings: Vec::new() })
        }.await;
        let _ = done.send(work);
        Ok(())
    }).await;
    result
        .await
        .map_err(|_| internal_error(anyhow::anyhow!("session control owner ended")))?
}

pub async fn exec_terminate_local(
    state: Arc<AppState>,
    daemon_session_id: String,
) -> Result<ExecTerminateResponse, HostRpcError> {
    if !state.config.allow_exec {
        return Err(logged_bad_request(
            RpcErrorCode::ExecDisabled,
            "command execution is disabled by daemon config",
        ));
    }
    if let Some(output) = state.sessions.output(&daemon_session_id).await {
        output.stop_process().await.map_err(internal_error)?;
    }
    let mut session = match state
        .sessions
        .lock_with_timeout(&daemon_session_id, EXEC_WRITE_SESSION_LOCK_TIMEOUT)
        .await
    {
        Ok(session) => session,
        Err(SessionLockError::UnknownSession) => {
            return Err(logged_bad_request(
                RpcErrorCode::UnknownSession,
                "Unknown daemon session",
            ));
        }
        Err(SessionLockError::TimedOut) => {
            return Err(crate::error::bad_request(
                RpcErrorCode::ExecSessionLockTimeout,
                format!("Timed out waiting for daemon session `{daemon_session_id}` lock"),
            ));
        }
    };
    session.terminate().await.map_err(internal_error)?;
    let output = session.output_handle();
    if !output.wait_finished(Duration::from_secs(5)).await {
        return Err(crate::error::bad_request(
            RpcErrorCode::RequestTimeout,
            "timed out waiting for terminated exec output to drain",
        ));
    }
    Ok(ExecTerminateResponse { terminated: true })
}

async fn prepare_exec_write_session(
    sessions: &super::store::SessionStore,
    req: &ExecWriteRequest,
) -> Result<SessionLease, HostRpcError> {
    let mut session = match sessions
        .lock_with_timeout(&req.daemon_session_id, EXEC_WRITE_SESSION_LOCK_TIMEOUT)
        .await
    {
        Ok(session) => session,
        Err(SessionLockError::UnknownSession) => {
            return Err(logged_bad_request(
                RpcErrorCode::UnknownSession,
                "Unknown daemon session",
            ));
        }
        Err(SessionLockError::TimedOut) => {
            return Err(crate::error::bad_request(
                RpcErrorCode::ExecSessionLockTimeout,
                format!(
                    "Timed out waiting for daemon session `{}` lock",
                    req.daemon_session_id
                ),
            ));
        }
    };

    if let Some(size) = req.pty_size {
        if size.rows == 0 || size.cols == 0 {
            return Err(logged_bad_request(
                RpcErrorCode::InvalidPtySize,
                "PTY rows and cols must be greater than zero",
            ));
        }
        session
            .resize_pty(size)
            .await
            .map_err(|err| logged_bad_request(RpcErrorCode::TtyUnsupported, err.to_string()))?;
    }

    if !req.chars.is_empty() && !session.tty {
        return Err(logged_bad_request(
            RpcErrorCode::StdinClosed,
            "stdin is closed for this session; rerun exec_command with tty=true to keep stdin open",
        ));
    }

    Ok(session)
}

pub struct PreparedExecStart {
    cwd: std::path::PathBuf,
    command: session::SpawnCommand,
    process_environment: crate::config::ProcessEnvironment,
    tty: bool,
}

/// Validate once before capacity admission; the prepared value owns the exact
/// paths, shell selection, and environment consumed by process creation.
pub fn prepare_exec_start(
    state: &Arc<AppState>,
    req: &ExecStartRequest,
) -> Result<PreparedExecStart, HostRpcError> {
    if !state.config.allow_exec {
        return Err(logged_bad_request(
            RpcErrorCode::ExecDisabled,
            "command execution is disabled by daemon config",
        ));
    }
    log_exec_start_request(state, req);
    let resolved_cwd =
        resolve_workdir_for_operation(state, req.workdir.as_deref()).map_err(internal_error)?;
    ensure_resolved_sandbox_access(state, SandboxAccess::ExecCwd, &resolved_cwd)
        .map_err(|err| logged_bad_request(RpcErrorCode::SandboxDenied, err.to_string()))?;
    let cwd = resolved_cwd.into_path_buf();
    let cwd_metadata = std::fs::metadata(&cwd).map_err(|error| {
        logged_bad_request(
            RpcErrorCode::BadRequest,
            format!("exec workdir `{}` is unavailable: {error}", cwd.display()),
        )
    })?;
    if !cwd_metadata.is_dir() {
        return Err(logged_bad_request(
            RpcErrorCode::BadRequest,
            format!("exec workdir `{}` is not a directory", cwd.display()),
        ));
    }
    ensure_requested_tty_supported(state, req.tty)?;
    let login = resolve_login_request(state, req.login)?;
    let shell = shell::selected_shell(
        req.shell.as_deref(),
        &state.default_shell,
        &state.config.process_environment,
        state.config.windows_posix_root.as_deref(),
    )
    .map_err(internal_error)?;
    let mut process_environment = state.config.process_environment.clone();
    shell::apply_session_environment_overrides(
        &mut process_environment,
        &shell,
        state.config.windows_posix_root.as_deref(),
    );
    tracing::debug!(
        target = %state.config.target,
        cwd = %cwd.display(),
        shell = %shell,
        login,
        "resolved exec request"
    );

    Ok(PreparedExecStart {
        cwd,
        command: shell::shell_command(&shell, login, &req.cmd),
        process_environment,
        tty: req.tty,
    })
}

fn ensure_requested_tty_supported(state: &Arc<AppState>, tty: bool) -> Result<(), HostRpcError> {
    if !tty {
        return Ok(());
    }
    if matches!(state.config.pty, crate::config::PtyMode::None) {
        return Err(logged_bad_request(
            RpcErrorCode::TtyDisabled,
            "tty is disabled by daemon config",
        ));
    }
    if !state.supports_pty {
        return Err(logged_bad_request(
            RpcErrorCode::TtyUnsupported,
            "tty is not supported on this host",
        ));
    }
    Ok(())
}

fn resolve_login_request(
    state: &Arc<AppState>,
    requested_login: Option<bool>,
) -> Result<bool, HostRpcError> {
    match requested_login {
        Some(true) if !state.config.allow_login_shell => Err(logged_bad_request(
            RpcErrorCode::LoginShellDisabled,
            "login shells are disabled by daemon config",
        )),
        Some(login) => Ok(login),
        None => Ok(state.config.allow_login_shell),
    }
}

fn log_exec_start_request(state: &Arc<AppState>, req: &ExecStartRequest) {
    let cmd_preview = remote_exec_util::preview_text(&req.cmd, 120);
    tracing::info!(
        target = %state.config.target,
        tty = req.tty,
        has_workdir = req.workdir.is_some(),
        requested_shell = req.shell.as_deref().unwrap_or("<default>"),
        cmd_preview = %cmd_preview,
        "exec_start received"
    );
}
