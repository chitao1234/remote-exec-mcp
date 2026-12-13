mod format;

use tokio::time::Instant;

use anyhow::Context;

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::public::{CommandToolResult, ExecCommandInput, WriteStdinInput};
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::rpc::{ExecStartRequest, ExecWarning};

use crate::exec_transcripts::{ExecFetch, ExecFetchHandoff, ExecViewStatus};
use crate::mcp_server::ToolCallOutput;
use format::{format_exec_text, prepend_warning_text};

struct WriteStdinCompletion {
    output: ToolCallOutput,
    running: bool,
    exit_code: Option<i32>,
}

#[derive(Clone, Copy)]
enum ExecOutputEntryPoint {
    ExecCommand,
    WriteStdin,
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

    let handoff = ExecFetchHandoff::for_creation();
    let request = ExecStartRequest {
        cmd: input.cmd,
        workdir: input.workdir,
        shell: input.shell,
        tty: input.tty,
        login: input.login,
    };
    let started = state
        .start_exec_command(input.target.clone(), request, handoff.cancellation())
        .await?;
    let deadline = started.acknowledged_at
        + std::time::Duration::from_millis(
            started
                .yield_policy
                .exec_command
                .resolve_ms(input.yield_time_ms),
        );
    started
        .view
        .wait_until_finished(deadline.saturating_duration_since(Instant::now()))
        .await;
    let mut handoff = started
        .view
        .prepare_fetch(input.max_output_tokens, handoff)
        .await?;
    let fetch = handoff.take_fetch();
    let output = push_output(
        input.target,
        Some(&started.public_session_id),
        fetch,
        started.warnings,
        !state.disable_structured_content,
        ExecOutputEntryPoint::ExecCommand,
    )?
    .with_exec_handoff(handoff);
    Ok(output)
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
    let chars = input.chars.unwrap_or_default();
    let had_input = !chars.is_empty();
    let wants_control = had_input || input.pty_size.is_some();
    let record = state
        .record_exec_use(&input.session_id, input.target.as_deref(), wants_control)
        .await?;
    let view = state
        .exec_view_for_record(&record, false)
        .await?
        .ok_or_else(|| {
            DomainError::new(
                RpcErrorCode::DaemonUnavailable,
                format!(
                    "exec output is temporarily unavailable for session `{}`; retry write_stdin",
                    record.session_id
                ),
            )
        })?;
    let poll = view.poll_access()?;
    let mut warnings = Vec::new();
    if wants_control {
        let rejection = match view.status() {
            ExecViewStatus::Exited => Some(RpcErrorCode::ExecSessionExited),
            ExecViewStatus::Lost => Some(RpcErrorCode::ExecSessionLost),
            ExecViewStatus::Running if view.is_closing() => Some(RpcErrorCode::ExecSessionClosing),
            ExecViewStatus::Running => None,
        };
        if let Some(code) = rejection {
            return Err(DomainError::new(code, "").into());
        }
        let written = state
            .write_exec_session(&record, chars, input.pty_size)
            .await?;
        warnings = written.warnings;
    } else {
        state.notify_exec_poll(&record).await?;
    }
    let acknowledged_at = Instant::now();
    if view.is_running() {
        let policy = state.exec_yield_policy(&record);
        let bucket = if had_input {
            policy.write_stdin_input
        } else {
            policy.write_stdin_poll
        };
        let deadline = acknowledged_at
            + std::time::Duration::from_millis(bucket.resolve_ms(input.yield_time_ms));
        view.wait_until_finished(deadline.saturating_duration_since(Instant::now()))
            .await;
    }
    let mut handoff = view
        .prepare_poll_fetch(input.max_output_tokens, ExecFetchHandoff::for_poll(), poll)
        .await?;
    let fetch = handoff.take_fetch();
    let running = fetch.running;
    let exit_code = fetch.exit_code;
    let output = push_output(
        state.session_target_name(&record).to_string(),
        Some(&record.session_id),
        fetch,
        warnings,
        !state.disable_structured_content,
        ExecOutputEntryPoint::WriteStdin,
    )?
    .with_exec_handoff(handoff);
    Ok(WriteStdinCompletion {
        output,
        running,
        exit_code,
    })
}

fn push_output(
    target: String,
    session_id: Option<&str>,
    fetch: ExecFetch,
    warnings: Vec<ExecWarning>,
    structured: bool,
    entry_point: ExecOutputEntryPoint,
) -> anyhow::Result<ToolCallOutput> {
    let result = CommandToolResult {
        target,
        chunk_id: Some(new_chunk_id()),
        wall_time_seconds: fetch.wall_time_seconds,
        exit_code: fetch.exit_code,
        session_id: fetch
            .running
            .then(|| session_id.unwrap_or_default().to_string()),
        original_token_count: Some(u32::try_from(fetch.delta_token_count).unwrap_or(u32::MAX)),
        output: fetch.text,
        status: fetch.status.wire_value().to_string(),
        error: fetch.error.map(crate::error_context::render),
        output_path: fetch.output_path,
        warnings,
    };
    let text = prepend_warning_text(
        format_exec_text(
            &result,
            matches!(entry_point, ExecOutputEntryPoint::ExecCommand),
        ),
        &result.warnings,
    );
    ToolCallOutput::text_result(text, result, structured)
}

fn new_chunk_id() -> String {
    let id = uuid::Uuid::new_v4().simple().to_string();
    id[..6].to_string()
}
