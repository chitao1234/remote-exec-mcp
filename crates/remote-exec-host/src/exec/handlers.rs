use std::sync::Arc;
#[cfg(all(test, unix))]
use std::time::Duration;
use std::{io, path::Path};

use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::rpc::{ExecControlResponse, ExecStartRequest, ExecWarning, RpcErrorCode};
use remote_exec_proto::wire_contract::ExecInterruptRequest;
use remote_exec_proto::wire_contract::ExecStopped;
use tokio_util::sync::CancellationToken;

use crate::{AppState, HostRpcError, error::logged_bad_request, sandbox::SandboxAccess};

use super::{
    policy::{ensure_resolved_sandbox_access, internal_error, resolve_workdir_for_operation},
    session, shell,
    store::{ExecOwner, SessionRef},
};

pub async fn exec_start_local(
    state: Arc<AppState>,
    req: ExecStartRequest,
) -> Result<ExecControlResponse, HostRpcError> {
    let owner = local_owner(&state);
    let prepared = prepare_exec_start(&state, req)?;
    let (response, _creation) =
        exec_start_prepared_local_for_owner(state, prepared, &owner, &CancellationToken::new())
            .await?;
    Ok(response)
}

/// The creator owns the returned interest across publication and takeover.
pub async fn exec_start_prepared_local_for_owner(
    state: Arc<AppState>,
    prepared: PreparedExecStart,
    owner: &ExecOwner,
    connection: &CancellationToken,
) -> Result<(ExecControlResponse, session::SessionCreationInterest), HostRpcError> {
    let reservation = state.reserve_exec_slot(owner, connection).await?;
    check_execution(owner, connection)?;
    validate_workdir(&prepared.cwd)?;
    let daemon_session_id = crate::ids::new_exec_session_id();
    let session = session::spawn_with_windows_pty_backend_override(
        &prepared.command,
        &prepared.cwd,
        prepared.tty,
        state.windows_pty_backend_override,
        &prepared.process_environment,
        &state.replay_root,
    )
    .map_err(internal_error)?;
    let creation = session.output_handle().creation_interest();

    let insert = state
        .sessions
        .insert_reserved(daemon_session_id.clone(), session, reservation);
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

/// A finite input operation owns only one bounded block at a time. PTY writes
/// hold the physical writer lease and a control permit until cleanup without
/// locking LiveSession while waiting for input. Non-PTY interrupt candidates
/// buffer their few bytes until FIN.
pub struct ExecInput {
    response: ExecControlResponse,
    source: SessionRef,
    writer: session::output_pump::SessionWriter,
    _serial: Option<tokio::sync::OwnedMutexGuard<()>>,
    _permit: Option<tokio::sync::OwnedSemaphorePermit>,
    owner: ExecOwner,
    connection: CancellationToken,
    request: CancellationToken,
    deadline: tokio::time::Instant,
    expected: u64,
    received: u64,
    interrupt: Option<[u8; b"Ctrl+C".len()]>,
    carry: Vec<u8>,
    last_cr: bool,
    started: bool,
}

fn input_write_error(error: std::io::Error, queued: bool) -> HostRpcError {
    let code = match error.kind() {
        std::io::ErrorKind::TimedOut if queued => RpcErrorCode::ExecSessionLockTimeout,
        std::io::ErrorKind::TimedOut => RpcErrorCode::StdinWriteTimeout,
        std::io::ErrorKind::Interrupted => RpcErrorCode::RequestTimeout,
        std::io::ErrorKind::BrokenPipe
        | std::io::ErrorKind::WriteZero
        | std::io::ErrorKind::NotConnected
        | std::io::ErrorKind::ConnectionReset => RpcErrorCode::StdinClosed,
        _ => RpcErrorCode::Internal,
    };
    if code == RpcErrorCode::Internal {
        tracing::error!(%error, "native stdin write failed");
    }
    remote_exec_proto::system_error::with_io(
        HostRpcError::new(code, "").with_operation("exec_write"),
        None,
        &error,
    )
}

impl ExecInput {
    fn pending_input(&self) -> bool {
        self.received != self.expected || !self.carry.is_empty()
    }

    fn interruption_error(&self, queued: bool) -> HostRpcError {
        if let Err(error) = check_execution(&self.owner, &self.connection) {
            return error;
        }
        if self.request.is_cancelled() {
            return logged_bad_request(RpcErrorCode::RequestTimeout, "session input was cancelled");
        }
        if queued || self.pending_input() {
            if let Some(error) = self.source.input_rejection() {
                return error;
            }
        }
        logged_bad_request(
            if queued {
                RpcErrorCode::ExecSessionLockTimeout
            } else {
                RpcErrorCode::StdinWriteTimeout
            },
            "session input deadline expired",
        )
    }

    pub async fn cancelled(&self) -> HostRpcError {
        tokio::select! {
            _ = self.request.cancelled() => {},
            _ = self.connection.cancelled() => {},
            _ = self.owner.expired() => {},
            _ = async {
                if self.pending_input() { self.source.output.control_cancelled().await }
                else { std::future::pending().await }
            } => {},
            _ = tokio::time::sleep_until(self.deadline) => {},
        };
        self.interruption_error(false)
    }

    pub async fn write_chunk(&mut self, bytes: &[u8]) -> Result<(), HostRpcError> {
        check_execution(&self.owner, &self.connection)?;
        if self.request.is_cancelled()
            || (self.pending_input() && self.source.output.control_is_closed())
            || tokio::time::Instant::now() >= self.deadline
        {
            return Err(self.interruption_error(false));
        }
        if bytes.len() as u64 > self.expected.saturating_sub(self.received) {
            return Err(logged_bad_request(
                RpcErrorCode::BadRequest,
                "stdin exceeds its declared input length",
            )
            .with_extension("reason", ExtensionValue::string("stdin_length")));
        }
        if let Some(interrupt) = &mut self.interrupt {
            let offset = self.received as usize;
            interrupt[offset..offset + bytes.len()].copy_from_slice(bytes);
            self.received += bytes.len() as u64;
            return Ok(());
        }
        self.received += bytes.len() as u64;
        let mut combined = Vec::new();
        let bytes = if self.carry.is_empty() {
            bytes
        } else {
            combined.append(&mut self.carry);
            combined.extend_from_slice(bytes);
            &combined
        };
        let valid = match std::str::from_utf8(bytes) {
            Ok(text) => text.len(),
            Err(error) if error.error_len().is_none() => error.valid_up_to(),
            Err(_) => {
                return Err(logged_bad_request(
                    RpcErrorCode::BadRequest,
                    "stdin is not valid UTF-8",
                )
                .with_extension("reason", ExtensionValue::string("stdin_utf8")));
            }
        };
        self.carry.extend_from_slice(&bytes[valid..]);
        let text = std::str::from_utf8(&bytes[..valid]).expect("validated stdin");
        // Input is TTY text. CR/LF folding retains only its previous-byte state
        // across network blocks, not a second whole normalized request.
        let mut normalized = String::with_capacity(text.len());
        for ch in text.chars() {
            match ch {
                '\r' => {
                    normalized.push('\r');
                    self.last_cr = true;
                }
                '\n' => {
                    if !self.last_cr {
                        normalized.push('\r');
                    }
                    self.last_cr = false;
                }
                _ => {
                    normalized.push(ch);
                    self.last_cr = false;
                }
            }
        }
        if normalized.is_empty() {
            return Ok(());
        }
        self.started = true;
        let writing =
            self.writer
                .write_unserialized(&normalized, self.deadline, &self.source.output);
        tokio::pin!(writing);
        let result = tokio::select! {
            biased;
            _ = self.request.cancelled() => {
                self.stop_after_input_failure().await;
                let _ = writing.await;
                Err(std::io::Error::new(std::io::ErrorKind::Interrupted, "session input was cancelled"))
            },
            _ = self.connection.cancelled() => {
                self.stop_after_input_failure().await;
                let _ = writing.await;
                Err(std::io::Error::new(std::io::ErrorKind::Interrupted, "connection lease has ended"))
            },
            _ = self.owner.expired() => {
                self.stop_after_input_failure().await;
                let _ = writing.await;
                Err(std::io::Error::new(std::io::ErrorKind::Interrupted, "broker resource owner has expired"))
            },
            result = &mut writing => result,
        };
        result.map_err(|error| input_write_error(error, false))
    }

    async fn stop_after_input_failure(&self) {
        if let Err(error) = self.source.output.stop_process().await {
            tracing::error!(error = %format!("{error:#}"), "failed to stop exec after stdin interruption");
        }
    }

    pub async fn abort(self) {
        if self.started {
            self.stop_after_input_failure().await;
        }
    }

    pub async fn finish(self) -> Result<ExecControlResponse, HostRpcError> {
        if self.received != self.expected || !self.carry.is_empty() {
            let reason = if self.received != self.expected {
                "stdin_length"
            } else {
                "stdin_utf8"
            };
            self.abort().await;
            return Err(logged_bad_request(
                RpcErrorCode::BadRequest,
                "stdin input is truncated or ends in incomplete UTF-8",
            )
            .with_extension("reason", ExtensionValue::string(reason)));
        }
        if let Err(error) = check_execution(&self.owner, &self.connection) {
            self.abort().await;
            return Err(error);
        }
        // Polls and interrupt candidates can outlive registry removal while
        // waiting for FIN. Their reference retains this exact source's token.
        if let Err(error) = self.source.check_present() {
            self.abort().await;
            return Err(error);
        }
        // Every declared byte and resize has already succeeded. Process exit
        // or stop may close later input while FIN is in flight; it cannot undo
        // that completed write. Caller/owner/deadline cancellation still fails.
        if self.request.is_cancelled() || tokio::time::Instant::now() >= self.deadline {
            let error = self.interruption_error(false);
            self.abort().await;
            return Err(error);
        }
        if let Some(interrupt) = self.interrupt {
            if let Some(error) = self.source.input_rejection() {
                return Err(error);
            }
            let bytes = &interrupt[..self.received as usize];
            if bytes != b"\x03"
                && !bytes.eq_ignore_ascii_case(b"^C")
                && !bytes.eq_ignore_ascii_case(b"Ctrl+C")
                && !bytes.eq_ignore_ascii_case(b"Ctrl-C")
            {
                return Err(HostRpcError::new(RpcErrorCode::InvalidNonPtyInput, ""));
            }
            self.source.output.interrupt_process();
        }
        Ok(self.response)
    }
}

pub async fn prepare_exec_input(
    state: Arc<AppState>,
    metadata: remote_exec_proto::wire_contract::ExecWriteStart,
    allow_legacy_interrupt_candidate: bool,
    owner: ExecOwner,
    connection: CancellationToken,
    request: CancellationToken,
    deadline: tokio::time::Instant,
) -> Result<ExecInput, HostRpcError> {
    if !state.config.allow_exec {
        return Err(logged_bad_request(
            RpcErrorCode::ExecDisabled,
            "command execution is disabled by daemon config",
        ));
    }
    check_execution(&owner, &connection)?;
    let id = &metadata.daemon_session_id;
    let (source, permit) = state.sessions.admit_input(
        id,
        &owner,
        metadata.content_bytes != 0 || metadata.pty_size.is_some(),
    )?;
    let mut input = ExecInput {
        response: ExecControlResponse {
            daemon_session_id: id.clone(),
            daemon_instance_id: state.daemon_instance_id.clone(),
            warnings: Vec::new(),
        },
        source,
        writer: session::output_pump::SessionWriter::Closed,
        _serial: None,
        _permit: permit,
        owner,
        connection,
        request,
        deadline,
        expected: metadata.content_bytes,
        received: 0,
        interrupt: None,
        carry: Vec::new(),
        last_cr: false,
        started: false,
    };
    if metadata.content_bytes == 0 && metadata.pty_size.is_none() {
        return Ok(input);
    }
    if !input.source.output.has_pty() {
        if allow_legacy_interrupt_candidate
            && metadata.pty_size.is_none()
            && matches!(metadata.content_bytes, 1 | 2 | 6)
        {
            input.interrupt = Some([0; b"Ctrl+C".len()]);
            return Ok(input);
        }
        return Err(if metadata.content_bytes > 0 {
            HostRpcError::new(RpcErrorCode::InvalidNonPtyInput, "")
        } else {
            logged_bad_request(
                RpcErrorCode::TtyUnsupported,
                "PTY resize requires a tty session",
            )
        });
    }
    let output = &input.source.output;
    let prepare = async {
        let writer = output.input_writer();
        let serial = writer
            .acquire(deadline, output)
            .await
            .map_err(|error| input_write_error(error, true))?;
        check_execution(&input.owner, &input.connection)?;
        if input.request.is_cancelled() || tokio::time::Instant::now() >= deadline {
            return Err(input.interruption_error(true));
        }
        if let Some(error) = input.source.input_rejection() {
            return Err(error);
        }
        if let Some(size) = metadata.pty_size {
            if size.rows == 0 || size.cols == 0 {
                return Err(logged_bad_request(
                    RpcErrorCode::InvalidPtySize,
                    "PTY rows and cols must be greater than zero",
                ));
            }
            output
                .resize_pty(size)
                .map_err(|err| logged_bad_request(RpcErrorCode::TtyUnsupported, err.to_string()))?;
        }
        Ok::<_, HostRpcError>((writer, serial))
    };
    let (writer, serial) = tokio::select! {
        biased;
        _ = input.source.output.control_cancelled() => return Err(input.interruption_error(true)),
        _ = input.cancelled() => return Err(input.interruption_error(true)),
        result = prepare => result?,
    };
    input.writer = writer;
    input._serial = Some(serial);
    Ok(input)
}

pub async fn exec_stop_local(
    state: Arc<AppState>,
    daemon_session_id: String,
) -> Result<ExecStopped, HostRpcError> {
    let owner = local_owner(&state);
    exec_stop_for_owner(state, daemon_session_id, &owner, &CancellationToken::new()).await
}

pub async fn exec_stop_for_owner(
    state: Arc<AppState>,
    daemon_session_id: String,
    owner: &ExecOwner,
    connection: &CancellationToken,
) -> Result<ExecStopped, HostRpcError> {
    if !state.config.allow_exec {
        return Err(logged_bad_request(
            RpcErrorCode::ExecDisabled,
            "command execution is disabled by daemon config",
        ));
    }
    check_execution(owner, connection)?;
    let output = state
        .sessions
        .authorized_output(&daemon_session_id, owner)?
        .ok_or_else(|| {
            logged_bad_request(RpcErrorCode::UnknownSession, "Unknown daemon session")
        })?;
    state
        .spawn_background_task("exec-stop", async move { output.stop_process().await })
        .await;
    Ok(ExecStopped {})
}

pub async fn exec_interrupt_for_owner(
    state: Arc<AppState>,
    request: ExecInterruptRequest,
    owner: &ExecOwner,
    connection: &CancellationToken,
) -> Result<ExecControlResponse, HostRpcError> {
    if !state.config.allow_exec {
        return Err(logged_bad_request(
            RpcErrorCode::ExecDisabled,
            "command execution is disabled by daemon config",
        ));
    }
    check_execution(owner, connection)?;
    let output = state
        .sessions
        .authorized_output(&request.daemon_session_id, owner)?
        .ok_or_else(|| {
            logged_bad_request(RpcErrorCode::UnknownSession, "Unknown daemon session")
        })?;
    if output.has_pty() {
        return Err(logged_bad_request(
            RpcErrorCode::BadRequest,
            "explicit interrupt is only valid for non-PTY sessions",
        ));
    }
    if output.exit_status().is_some() {
        return Err(HostRpcError::new(RpcErrorCode::ExecSessionExited, ""));
    }
    if output.control_is_closed() {
        return Err(HostRpcError::new(RpcErrorCode::ExecSessionClosing, ""));
    }
    output.interrupt_process();
    Ok(ExecControlResponse {
        daemon_session_id: request.daemon_session_id,
        daemon_instance_id: state.daemon_instance_id.clone(),
        warnings: Vec::new(),
    })
}

fn local_owner(state: &AppState) -> ExecOwner {
    ExecOwner::new(
        "local".into(),
        CancellationToken::new(),
        state.config.max_open_sessions,
    )
}

fn check_execution(owner: &ExecOwner, connection: &CancellationToken) -> Result<(), HostRpcError> {
    owner.check_active()?;
    if connection.is_cancelled() {
        return Err(logged_bad_request(
            RpcErrorCode::DaemonUnavailable,
            "connection lease has ended",
        ));
    }
    Ok(())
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
    req: ExecStartRequest,
) -> Result<PreparedExecStart, HostRpcError> {
    if !state.config.allow_exec {
        return Err(logged_bad_request(
            RpcErrorCode::ExecDisabled,
            "command execution is disabled by daemon config",
        ));
    }
    log_exec_start_request(state, &req);
    let requested_workdir = req
        .workdir
        .as_deref()
        .map(std::path::PathBuf::from)
        .unwrap_or_else(|| state.config.default_workdir.clone());
    let resolved_cwd = resolve_workdir_for_operation(state, req.workdir.as_deref())
        .map_err(|_| invalid_workdir(&requested_workdir, "invalid_path", None))?;
    ensure_resolved_sandbox_access(state, SandboxAccess::ExecCwd, &resolved_cwd)
        .map_err(|err| logged_bad_request(RpcErrorCode::SandboxDenied, err.to_string()))?;
    let cwd = resolved_cwd.into_path_buf();
    validate_workdir(&cwd)?;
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
        command: shell::shell_command(&shell, login, req.cmd),
        process_environment,
        tty: req.tty,
    })
}

fn validate_workdir(path: &Path) -> Result<(), HostRpcError> {
    let metadata = std::fs::metadata(path).map_err(|error| {
        let reason = match error.kind() {
            io::ErrorKind::NotFound => "not_found",
            io::ErrorKind::NotADirectory => "not_directory",
            _ => "unavailable",
        };
        invalid_workdir(path, reason, Some(error))
    })?;
    if !metadata.is_dir() {
        return Err(invalid_workdir(path, "not_directory", None));
    }
    Ok(())
}

fn invalid_workdir(path: &Path, reason: &str, cause: Option<io::Error>) -> HostRpcError {
    let error = HostRpcError::new(RpcErrorCode::InvalidWorkdir, "")
        .with_extension(
            "workdir",
            ExtensionValue::string(crate::host_path::display_path(path).into_owned()),
        )
        .with_extension("reason", ExtensionValue::string(reason));
    match cause {
        Some(cause) => remote_exec_proto::system_error::with_io(error, None, &cause),
        None => error,
    }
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

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use std::task::Poll;

    #[test]
    fn stdin_error_codes_follow_typed_causes_instead_of_messages() {
        for (error, queued, code) in [
            (
                std::io::Error::new(std::io::ErrorKind::TimedOut, "deadline reached"),
                false,
                RpcErrorCode::StdinWriteTimeout,
            ),
            (
                std::io::Error::new(std::io::ErrorKind::TimedOut, "no text matching"),
                true,
                RpcErrorCode::ExecSessionLockTimeout,
            ),
            (
                std::io::Error::new(std::io::ErrorKind::BrokenPipe, "closed endpoint"),
                false,
                RpcErrorCode::StdinClosed,
            ),
            (
                std::io::Error::new(std::io::ErrorKind::Interrupted, "owner cancelled"),
                false,
                RpcErrorCode::RequestTimeout,
            ),
            (
                std::io::Error::other("unrelated native detail contains timed out"),
                false,
                RpcErrorCode::Internal,
            ),
            (
                std::io::Error::from_raw_os_error(nix::libc::EIO),
                false,
                RpcErrorCode::Internal,
            ),
        ] {
            let result = input_write_error(error, queued);
            assert_eq!(result.code.as_str(), code.wire_value());
            assert_eq!(result.operation.as_deref(), Some("exec_write"));
        }
    }

    #[test]
    fn exec_start_classifies_missing_and_non_directory_workdirs() {
        let temp = tempfile::tempdir().unwrap();
        let state = Arc::new(
            crate::build_runtime_state(crate::HostRuntimeConfig {
                target: "workdir-test".into(),
                daemon_id: "workdir-test".into(),
                default_workdir: temp.path().to_path_buf(),
                windows_posix_root: None,
                sandbox: None,
                enable_transfer_compression: false,
                transfer_limits: Default::default(),
                max_open_sessions: 1,
                allow_login_shell: false,
                allow_exec: true,
                allow_apply_patch: false,
                pty: crate::PtyMode::Auto,
                default_shell: None,
                yield_time: Default::default(),
                exec_replay: crate::ExecReplayConfig {
                    dir: temp.path().join("replay"),
                    ..Default::default()
                },
                port_forward_limits: Default::default(),
                experimental_apply_patch_target_encoding_autodetect: false,
                process_environment: crate::ProcessEnvironment::capture_current(),
            })
            .unwrap(),
        );
        let file = temp.path().join("file");
        std::fs::write(&file, "not a directory").unwrap();
        let missing = temp.path().join("missing");
        let child_of_file = file.join("child");

        for (workdir, reason, system_kind) in [
            (&missing, "not_found", Some("not_found")),
            (&file, "not_directory", None),
            (&child_of_file, "not_directory", Some("not_a_directory")),
        ] {
            let request = ExecStartRequest {
                cmd: "true".into(),
                workdir: Some(workdir.to_string_lossy().into_owned()),
                shell: None,
                tty: false,
                login: Some(false),
            };
            let error = match prepare_exec_start(&state, request) {
                Ok(_) => panic!("invalid workdir was accepted"),
                Err(error) => error,
            };
            assert_eq!(
                error.code.as_str(),
                RpcErrorCode::InvalidWorkdir.wire_value()
            );
            assert_eq!(
                error.details.get("reason").and_then(ExtensionValue::as_str),
                Some(reason)
            );
            assert_eq!(
                error
                    .details
                    .get("workdir")
                    .and_then(ExtensionValue::as_str),
                Some(workdir.to_string_lossy().as_ref())
            );
            assert_eq!(
                error.system.as_ref().map(|system| system.kind.as_str()),
                system_kind
            );
        }
    }

    async fn input_test_state() -> (tempfile::TempDir, Arc<AppState>) {
        let temp = tempfile::tempdir().unwrap();
        let state = Arc::new(
            crate::build_runtime_state(crate::HostRuntimeConfig {
                target: "control-test".into(),
                daemon_id: "control-test".into(),
                default_workdir: temp.path().to_path_buf(),
                windows_posix_root: None,
                sandbox: None,
                enable_transfer_compression: false,
                transfer_limits: Default::default(),
                max_open_sessions: 1,
                allow_login_shell: false,
                allow_exec: true,
                allow_apply_patch: false,
                pty: crate::PtyMode::Auto,
                default_shell: None,
                yield_time: Default::default(),
                exec_replay: crate::ExecReplayConfig {
                    dir: temp.path().join("replay"),
                    ..Default::default()
                },
                port_forward_limits: Default::default(),
                experimental_apply_patch_target_encoding_autodetect: false,
                process_environment: crate::ProcessEnvironment::capture_current(),
            })
            .unwrap(),
        );
        let process = session::spawn_test_session(
            &["/bin/sh".into(), "-c".into(), "sleep 30".into()],
            temp.path(),
            true,
            &state.config.process_environment,
        )
        .unwrap();
        let reservation = state.sessions.reserve_slot("owner").await.unwrap();
        state
            .sessions
            .insert_reserved("queued".into(), process, reservation);
        (temp, state)
    }

    #[tokio::test]
    async fn stdin_control_rejects_a_full_queue_and_a_wait_expiry_then_reuses_the_lane() {
        let (_temp, state) = input_test_state().await;
        let owner = ExecOwner::new("owner".into(), CancellationToken::new(), 1);
        let prepare = |budget| {
            prepare_exec_input(
                state.clone(),
                remote_exec_proto::wire_contract::ExecWriteStart {
                    daemon_session_id: "queued".into(),
                    content_bytes: 0,
                    pty_size: Some(remote_exec_proto::rpc::ExecPtySize { rows: 32, cols: 96 }),
                },
                false,
                owner.clone(),
                CancellationToken::new(),
                CancellationToken::new(),
                tokio::time::Instant::now() + budget,
            )
        };
        let mut admissions = Vec::new();
        let full = loop {
            match state.sessions.admit_input("queued", &owner, true) {
                Ok(admission) => admissions.push(admission),
                Err(error) => break error,
            }
        };
        assert_eq!(full.code.as_str(), RpcErrorCode::DaemonBusy.wire_value());
        let Err(error) = prepare(Duration::from_secs(2)).await else {
            panic!("control was accepted with every queue slot held");
        };
        assert_eq!(error.code.as_str(), RpcErrorCode::DaemonBusy.wire_value());
        drop(admissions);

        let held = prepare(Duration::from_secs(2)).await.unwrap();
        let Err(error) = prepare(Duration::from_millis(100)).await else {
            panic!("control was accepted while the input lane was held");
        };
        assert_eq!(
            error.code.as_str(),
            RpcErrorCode::ExecSessionLockTimeout.wire_value()
        );
        drop(held);
        // Input uses its resolved native source, not LiveSession's legacy
        // mutable read cursor or its mutex.
        let held_session = state.sessions.lock("queued").await.unwrap();
        let control = prepare(Duration::from_secs(2)).await.unwrap();
        assert_eq!(control.finish().await.unwrap().daemon_session_id, "queued");
        drop(held_session);

        state.sessions.evict("queued").await.unwrap();
    }

    #[tokio::test]
    async fn queued_control_rechecks_owner_connection_and_request_before_resize() {
        for invalidation in ["owner", "connection", "request", "stop"] {
            let (_temp, state) = input_test_state().await;
            let held_control = prepare_exec_input(
                state.clone(),
                remote_exec_proto::wire_contract::ExecWriteStart {
                    daemon_session_id: "queued".into(),
                    content_bytes: 0,
                    pty_size: Some(remote_exec_proto::rpc::ExecPtySize { rows: 32, cols: 96 }),
                },
                false,
                ExecOwner::new("owner".into(), CancellationToken::new(), 1),
                CancellationToken::new(),
                CancellationToken::new(),
                tokio::time::Instant::now() + Duration::from_secs(5),
            )
            .await
            .unwrap();
            let expiry = CancellationToken::new();
            let owner = ExecOwner::new("owner".into(), expiry.clone(), 1);
            let connection = CancellationToken::new();
            let request = CancellationToken::new();
            let input = remote_exec_proto::wire_contract::ExecWriteStart {
                daemon_session_id: "queued".into(),
                content_bytes: 1,
                pty_size: Some(remote_exec_proto::rpc::ExecPtySize {
                    rows: 37,
                    cols: 101,
                }),
            };
            let preparing = prepare_exec_input(
                state.clone(),
                input,
                false,
                owner,
                connection.clone(),
                request.clone(),
                tokio::time::Instant::now() + Duration::from_secs(5),
            );
            tokio::pin!(preparing);
            std::future::poll_fn(|cx| {
                assert!(preparing.as_mut().poll(cx).is_pending());
                Poll::Ready(())
            })
            .await;
            match invalidation {
                "owner" => expiry.cancel(),
                "connection" => connection.cancel(),
                "request" => request.cancel(),
                "stop" => held_control.source.output.request_stop(),
                _ => unreachable!(),
            }
            drop(held_control);
            let error = match preparing.await {
                Ok(_) => panic!("invalid queued control executed"),
                Err(error) => error,
            };
            assert_eq!(
                error.code.as_str(),
                if invalidation == "request" {
                    RpcErrorCode::RequestTimeout.wire_value()
                } else if invalidation == "stop" {
                    RpcErrorCode::ExecSessionClosing.wire_value()
                } else {
                    RpcErrorCode::DaemonUnavailable.wire_value()
                }
            );
            state.sessions.evict("queued").await.unwrap();
        }
    }
}
