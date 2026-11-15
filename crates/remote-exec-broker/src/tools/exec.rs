mod format;

use tokio::time::Instant;

use anyhow::Context;

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::public::{CommandToolResult, ExecCommandInput, WriteStdinInput};
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::rpc::{
    ExecCompletedResponse, ExecOutputResponse, ExecResponse, ExecRunningResponse, ExecStartRequest,
    ExecWarning,
};

use crate::exec_transcripts::{ExecFetch, ExecViewStatus};
use crate::mcp_server::ToolCallOutput;
use format::{format_exec_text_with_status, prepend_warning_text};

struct WriteStdinCompletion {
    output: ToolCallOutput,
    running: bool,
    exit_code: Option<i32>,
}

pub async fn exec_command(
    state: &crate::BrokerState,
    input: ExecCommandInput,
) -> anyhow::Result<ToolCallOutput> {
    if let Some(workdir) = &input.workdir {
        crate::tools::validate_path(workdir, "workdir")?;
    }
    crate::request_context::set_current_target(input.target.as_str());
    let cmd_preview = remote_exec_util::preview_text(&input.cmd, 120);
    tracing::info!(
        tool = "exec_command",
        target = %input.target,
        tty = input.tty,
        has_workdir = input.workdir.is_some(),
        has_shell = input.shell.is_some(),
        cmd_preview = %cmd_preview,
        "exec command requested"
    );

    let setup = state.begin_non_resumable_operation();
    let mut admission = state.reserve_exec_mapping().await?;

    let request = ExecStartRequest {
        cmd: input.cmd.clone(),
        workdir: input.workdir.clone(),
        shell: input.shell.clone(),
        tty: input.tty,
        login: input.login,
    };
    let response = match state.exec_start(&input.target, &request).await {
        Ok(response) => response,
        Err(error) if daemon_reports_owned_session_capacity(&error) => {
            let (daemon_id, _) = state.target_daemon_identity(&input.target).await?;
            let Some(evicted_session_id) =
                state.evict_lru_exec_mapping_for_daemon(&daemon_id).await?
            else {
                return Err(error);
            };
            admission
                .evicted_session_ids
                .push(evicted_session_id.clone());
            state
                .exec_start(&input.target, &request)
                .await
                .with_context(|| {
                    format!(
                        "evicted mapped exec session `{evicted_session_id}` while recovering from daemon session capacity; retry failed"
                    )
                })?
        }
        Err(error) => return Err(error),
    };
    let acknowledged_at = Instant::now();
    anyhow::ensure!(
        !response.daemon_session_id.is_empty() && !response.daemon_instance_id.is_empty(),
        "daemon returned malformed exec acknowledgement: missing session or instance identifier"
    );
    let policy = state.exec_yield_policy(&input.target).await?;
    let deadline = acknowledged_at
        + std::time::Duration::from_millis(policy.exec_command.resolve_ms(input.yield_time_ms));
    let mut warnings = response.warnings;
    warnings.extend(
        admission
            .evicted_session_ids
            .iter()
            .map(|id| ExecWarning::session_evicted(id)),
    );
    let started = state
        .start_exec_stream(
            &input.target,
            &response.daemon_session_id,
            &response.daemon_instance_id,
            &input.cmd,
            &mut admission,
        )
        .await?
        .context("exec transcript service is unavailable")?;
    drop(setup);
    started
        .view
        .wait_until_finished(deadline.saturating_duration_since(Instant::now()))
        .await;
    let fetch = started
        .view
        .fetch_and_persist(input.max_output_tokens, |offset| {
            state.record_exec_delivered(&started.public_session_id, offset)
        })
        .await?;
    let output = push_output(
        input.target,
        input.cmd,
        Some(&started.public_session_id),
        &fetch,
        warnings,
    )?;
    if !fetch.running {
        state
            .remove_exec_session(&started.public_session_id)
            .await?;
    }
    Ok(output)
}

fn daemon_reports_owned_session_capacity(error: &anyhow::Error) -> bool {
    error.downcast_ref::<DomainError>().is_some_and(|error| {
        error.code.as_str() == RpcErrorCode::ExecSessionLimitExceeded.wire_value()
            && error
                .details
                .get("same_owner_sessions")
                .and_then(serde_json::Value::as_u64)
                .is_some_and(|count| count > 0)
    })
}

pub async fn write_stdin(
    state: &crate::BrokerState,
    input: WriteStdinInput,
) -> anyhow::Result<ToolCallOutput> {
    let session_id = input.session_id.clone();
    let requested_target = input.target.clone();
    if let Some(target) = &requested_target {
        crate::request_context::set_current_target(target.as_str());
    }
    let chars_len = input.chars.as_ref().map_or(0, |chars| chars.len());
    tracing::info!(
        tool = "write_stdin",
        session_id = %session_id,
        requested_target = requested_target.as_deref().unwrap_or("-"),
        chars_len,
        empty_poll = chars_len == 0,
        "exec stdin requested"
    );
    let result = write_stdin_inner(state, input)
        .await
        .context("write_stdin failed")?;
    tracing::info!(
        tool = "write_stdin",
        session_id = %session_id,
        requested_target = requested_target.as_deref().unwrap_or("-"),
        running = result.running,
        exit_code = result.exit_code.unwrap_or(-1),
        "exec stdin completed"
    );
    Ok(result.output)
}

async fn write_stdin_inner(
    state: &crate::BrokerState,
    input: WriteStdinInput,
) -> anyhow::Result<WriteStdinCompletion> {
    state
        .touch_exec_session(&input.session_id, input.target.as_deref())
        .await?;
    let view = state.exec_view(&input.session_id).await.ok_or_else(|| {
        anyhow::anyhow!(
            "exec output is temporarily unavailable for session `{}`; retry write_stdin",
            input.session_id
        )
    })?;
    let chars = input.chars.clone().unwrap_or_default();
    let mut warnings = Vec::new();
    if !chars.is_empty() || input.pty_size.is_some() {
        if view.status() != ExecViewStatus::Running {
            return Err(DomainError::new(
                RpcErrorCode::StdinClosed,
                "exec session has finished; poll without input to read remaining output",
            )
            .into());
        }
        let written = state
            .write_exec_session(
                &input.session_id,
                input.target.as_deref(),
                chars.clone(),
                input.pty_size,
            )
            .await?;
        warnings = written.response.warnings;
    }
    let acknowledged_at = Instant::now();
    if view.status() == ExecViewStatus::Running
        && (!chars.is_empty() || view.received() <= view.delivered())
    {
        let policy = state.exec_yield_policy(&view.target).await?;
        let bucket = if chars.is_empty() {
            policy.write_stdin_poll
        } else {
            policy.write_stdin_input
        };
        let deadline = acknowledged_at
            + std::time::Duration::from_millis(bucket.resolve_ms(input.yield_time_ms));
        let remaining = deadline.saturating_duration_since(Instant::now());
        if chars.is_empty() {
            view.wait_for_change(view.delivered(), remaining).await;
        } else {
            view.wait_until_finished(remaining).await;
        }
    }
    let fetch = view
        .fetch_and_persist(input.max_output_tokens, |offset| {
            state.record_exec_delivered(&input.session_id, offset)
        })
        .await?;
    let output = push_output(
        view.target.clone(),
        view.session_command.clone(),
        Some(&input.session_id),
        &fetch,
        warnings,
    )?;
    if !fetch.running {
        state.remove_exec_session(&input.session_id).await?;
    }
    Ok(WriteStdinCompletion {
        output,
        running: fetch.running,
        exit_code: fetch.exit_code,
    })
}

fn push_output(
    target: String,
    session_command: String,
    session_id: Option<&str>,
    fetch: &ExecFetch,
    warnings: Vec<ExecWarning>,
) -> anyhow::Result<ToolCallOutput> {
    let chunk_id = new_chunk_id();
    let output = ExecOutputResponse {
        daemon_instance_id: String::new(),
        running: fetch.running,
        chunk_id: Some(chunk_id),
        wall_time_seconds: fetch.wall_time_seconds,
        exit_code: fetch.exit_code,
        original_token_count: Some(u32::try_from(fetch.delta_token_count).unwrap_or(u32::MAX)),
        output: fetch.text.clone(),
        warnings: warnings.clone(),
    };
    let response = if fetch.running {
        ExecResponse::Running(ExecRunningResponse {
            daemon_session_id: session_id.unwrap_or_default().to_string(),
            output,
        })
    } else {
        ExecResponse::Completed(ExecCompletedResponse { output })
    };
    let status_note = match fetch.status {
        ExecViewStatus::Running => None,
        ExecViewStatus::Exited if fetch.exit_code.is_some() => None,
        ExecViewStatus::Exited => Some("Process exited".to_string()),
        ExecViewStatus::Lost => {
            Some("Process lost: the daemon no longer has this session".to_string())
        }
    };
    let text = prepend_warning_text(
        format_exec_text_with_status(
            Some(session_command.as_str()),
            &response,
            session_id,
            status_note.as_deref(),
        ),
        &warnings,
    );
    Ok(ToolCallOutput::text_and_structured(
        text,
        serde_json::to_value(CommandToolResult {
            target,
            chunk_id: response.output().chunk_id.clone(),
            wall_time_seconds: fetch.wall_time_seconds,
            exit_code: fetch.exit_code,
            session_id: fetch
                .running
                .then(|| session_id.unwrap_or_default().to_string()),
            session_command: Some(session_command),
            original_token_count: Some(u32::try_from(fetch.delta_token_count).unwrap_or(u32::MAX)),
            output: fetch.text.clone(),
            status: fetch.status.wire_value().to_string(),
            output_path: fetch.output_path.clone(),
            next_offset: fetch.to_offset,
            total_bytes: fetch.total_bytes,
            gap: fetch.gap,
            earliest_offset: fetch.earliest_offset,
            warnings,
        })?,
    ))
}

fn new_chunk_id() -> String {
    let id = uuid::Uuid::new_v4().simple().to_string();
    id[..6].to_string()
}
