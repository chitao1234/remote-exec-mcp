use std::sync::Arc;
use std::time::{Duration, Instant};

use remote_exec_proto::rpc::{
    ExecResponse, ExecStartRequest, ExecStartResponse, ExecWarning, ExecWriteRequest, RpcErrorCode,
};
use remote_exec_proto::wire_contract::ExecTerminateResponse;

use crate::{
    AppState, HostRpcError, config::YieldTimeOperation, error::logged_bad_request,
    sandbox::SandboxAccess,
};

use super::{
    policy::{
        ensure_resolved_sandbox_access, finish_response, internal_error, poll_until,
        resolve_workdir_for_operation, running_response, write_yield_time_operation,
    },
    session, shell,
    store::{SessionLease, SessionLockError},
    timing::EXEC_POLL_INTERVAL,
};

const EXEC_WRITE_SESSION_LOCK_TIMEOUT: Duration = Duration::from_secs(5);

pub async fn exec_start_local(
    state: Arc<AppState>,
    req: ExecStartRequest,
) -> Result<ExecResponse, HostRpcError> {
    exec_start_local_for_owner(state, req, "local").await
}

pub async fn exec_start_local_for_owner(
    state: Arc<AppState>,
    req: ExecStartRequest,
    owner: &str,
) -> Result<ExecResponse, HostRpcError> {
    if !state.config.allow_exec {
        return Err(logged_bad_request(
            RpcErrorCode::ExecDisabled,
            "command execution is disabled by daemon config",
        ));
    }
    log_exec_start_request(&state, &req);
    let prepared = prepare_exec_start(&state, &req)?;
    let reservation = state.sessions.reserve_slot(owner).await.map_err(|_| {
        HostRpcError::new(
            RpcErrorCode::ExecSessionLimitExceeded,
            "exec session limit reached",
        )
        .with_details(serde_json::json!({"limit": "daemon", "resource": "sessions"}))
    })?;
    let daemon_session_id = crate::ids::new_exec_session_id();
    let mut session = session::spawn_with_windows_pty_backend_override(
        &prepared.command,
        &prepared.cwd,
        req.tty,
        state.windows_pty_backend_override,
        &prepared.process_environment,
        &state.replay_root,
        &daemon_session_id,
    )
    .map_err(internal_error)?;

    let deadline = Instant::now() + Duration::from_millis(prepared.yield_time_ms);
    let mut output = String::new();

    while Instant::now() < deadline {
        let chunk = session.read_available().await.map_err(internal_error)?;
        if !chunk.is_empty() {
            output.push_str(&chunk);
        }

        if let Some(response) = completed_response_if_exited(
            state.as_ref(),
            &mut session,
            &mut output,
            req.max_output_tokens,
        )
        .await?
        {
            return Ok(response);
        }

        tokio::time::sleep(EXEC_POLL_INTERVAL).await;
    }

    let started = store_running_session(
        state.as_ref(),
        daemon_session_id,
        session,
        output,
        req.max_output_tokens,
        reservation,
    )
    .await?;
    tracing::info!(
        target = %state.config.target,
        daemon_session_id = %started.daemon_session_id,
        warnings = started.response.output().warnings.len(),
        wall_time_seconds = started.response.output().wall_time_seconds,
        output_bytes = started.response.output().output.len(),
        "exec_start left process running"
    );
    Ok(started.response)
}

pub async fn exec_write_local(
    state: Arc<AppState>,
    req: ExecWriteRequest,
) -> Result<ExecResponse, HostRpcError> {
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
    let mut session = prepare_exec_write_session(&state, &req).await?;

    session.write(&req.chars).await.map_err(internal_error)?;
    let yield_time_ms = state
        .config
        .yield_time
        .resolve_ms(write_yield_time_operation(&req.chars), req.yield_time_ms);
    let mut output = poll_until(&mut session, yield_time_ms)
        .await
        .map_err(internal_error)?;
    if let Some(response) = completed_response_if_exited(
        state.as_ref(),
        &mut session,
        &mut output,
        req.max_output_tokens,
    )
    .await?
    {
        tracing::info!(
            target = %state.config.target,
            daemon_session_id = %daemon_session_id,
            exit_code = response.output().exit_code.unwrap_or_default(),
            wall_time_seconds = response.output().wall_time_seconds,
            "exec_write completed session; retaining for attach delivery"
        );
        return Ok(response);
    }

    let response = running_response(
        &state.daemon_instance_id,
        daemon_session_id.clone(),
        &session,
        output,
        req.max_output_tokens,
        Vec::new(),
    );
    drop(session);
    tracing::info!(
        target = %state.config.target,
        daemon_session_id = %daemon_session_id,
        wall_time_seconds = response.output().wall_time_seconds,
        "exec_write left process running"
    );
    Ok(response)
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
    state: &Arc<AppState>,
    req: &ExecWriteRequest,
) -> Result<SessionLease, HostRpcError> {
    let mut session = match state
        .sessions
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

struct PreparedExecStart {
    cwd: std::path::PathBuf,
    command: session::SpawnCommand,
    process_environment: crate::config::ProcessEnvironment,
    yield_time_ms: u64,
}

fn prepare_exec_start(
    state: &Arc<AppState>,
    req: &ExecStartRequest,
) -> Result<PreparedExecStart, HostRpcError> {
    let resolved_cwd =
        resolve_workdir_for_operation(state, req.workdir.as_deref()).map_err(internal_error)?;
    ensure_resolved_sandbox_access(state, SandboxAccess::ExecCwd, &resolved_cwd)
        .map_err(|err| logged_bad_request(RpcErrorCode::SandboxDenied, err.to_string()))?;
    let cwd = resolved_cwd.into_path_buf();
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
    let yield_time_ms = state
        .config
        .yield_time
        .resolve_ms(YieldTimeOperation::ExecCommand, req.yield_time_ms);
    tracing::debug!(
        target = %state.config.target,
        cwd = %cwd.display(),
        shell = %shell,
        login,
        resolved_yield_time_ms = yield_time_ms,
        "resolved exec request"
    );

    Ok(PreparedExecStart {
        cwd,
        command: shell::shell_command(&shell, login, &req.cmd),
        process_environment,
        yield_time_ms,
    })
}

async fn finish_completed_response(
    state: &AppState,
    session: &mut session::LiveSession,
    mut output: String,
    max_output_tokens: Option<u32>,
) -> Result<ExecResponse, HostRpcError> {
    output.push_str(
        &super::output::drain_after_exit(session)
            .await
            .map_err(internal_error)?,
    );
    let response = finish_response(
        &state.daemon_instance_id,
        session,
        output,
        max_output_tokens,
    );
    Ok(response)
}

async fn completed_response_if_exited(
    state: &AppState,
    session: &mut session::LiveSession,
    output: &mut String,
    max_output_tokens: Option<u32>,
) -> Result<Option<ExecResponse>, HostRpcError> {
    if !session.has_exited().await.map_err(internal_error)? {
        return Ok(None);
    }

    finish_completed_response(state, session, std::mem::take(output), max_output_tokens)
        .await
        .map(Some)
}

async fn store_running_session(
    state: &AppState,
    daemon_session_id: String,
    session: session::LiveSession,
    output: String,
    max_output_tokens: Option<u32>,
    reservation: super::store::SessionReservation,
) -> Result<ExecStartResponse, HostRpcError> {
    let insert_outcome = state
        .sessions
        .insert_reserved(daemon_session_id.clone(), session, reservation)
        .await
        .map_err(|_| {
            HostRpcError::new(
                RpcErrorCode::ExecSessionLimitExceeded,
                "exec session limit reached",
            )
            .with_details(serde_json::json!({
                "limit": "daemon",
                "resource": "sessions"
            }))
        })?;
    let warnings = if insert_outcome.crossed_warning_threshold {
        vec![ExecWarning::session_limit_approaching(
            &state.config.target,
            insert_outcome.warning_threshold,
        )]
    } else {
        Vec::new()
    };
    let response = running_response(
        &state.daemon_instance_id,
        daemon_session_id.clone(),
        &insert_outcome.lease,
        output,
        max_output_tokens,
        warnings,
    );
    Ok(ExecStartResponse {
        daemon_session_id,
        response,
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
