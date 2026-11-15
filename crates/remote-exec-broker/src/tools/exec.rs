mod format;

use std::time::Duration;

use anyhow::Context;

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::public::{CommandToolResult, ExecCommandInput, WriteStdinInput};
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::rpc::{
    ExecCompletedResponse, ExecOutputResponse, ExecResponse, ExecRunningResponse, ExecStartRequest,
    ExecStartResponse, ExecWarning,
};

use crate::exec_transcripts::{ExecFetch, ExecViewStatus};
use crate::mcp_server::ToolCallOutput;
use format::{format_exec_text, format_exec_text_with_status, prepend_warning_text};

const DEFAULT_POLL_WAIT_MS: u64 = 5_000;
const DEFAULT_INPUT_WAIT_MS: u64 = 250;
const MAX_WAIT_MS: u64 = 300_000;
const INITIAL_REPLAY_WAIT: Duration = Duration::from_millis(100);
const INITIAL_READY_WAIT: Duration = Duration::from_millis(100);
const INPUT_RELAY_WAIT: Duration = Duration::from_millis(50);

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

    let _setup = state.begin_non_resumable_operation();
    let mut admission = state.reserve_exec_mapping().await?;

    let request = ExecStartRequest {
        cmd: input.cmd.clone(),
        workdir: input.workdir.clone(),
        shell: input.shell.clone(),
        tty: input.tty,
        yield_time_ms: input.yield_time_ms,
        max_output_tokens: input.max_output_tokens,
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
    validate_exec_response(&response)?;

    let session_command = input.cmd.clone();
    let mut registered_session_id = None;
    if response.running() {
        let start = exec_start_response(response.clone())?;
        let daemon_instance_id = start.response.output().daemon_instance_id.clone();
        let mut warnings = start.response.output().warnings.clone();
        warnings.extend(
            admission
                .evicted_session_ids
                .iter()
                .map(|session_id| ExecWarning::session_evicted(session_id)),
        );
        if let Some(stream) = state
            .attach_exec(&input.target, &start.daemon_session_id, 0)
            .await?
        {
            if let Some(started) = state
                .start_exec_stream(
                    &input.target,
                    &start.daemon_session_id,
                    &daemon_instance_id,
                    &session_command,
                    stream,
                    &mut admission,
                )
                .await?
            {
                let view = started.view;
                view.wait_until_ready(INITIAL_READY_WAIT).await;
                view.wait_until_received(view.target_total(), INITIAL_REPLAY_WAIT)
                    .await;
                let fetch = view
                    .fetch_and_persist(input.max_output_tokens, |offset| {
                        state.record_exec_delivered(&started.public_session_id, offset)
                    })
                    .await?;
                let running = fetch.running;
                let output = push_output(
                    input.target.clone(),
                    session_command.clone(),
                    Some(started.public_session_id.as_str()),
                    &fetch,
                    warnings,
                )?;
                tracing::info!(
                    tool = "exec_command",
                    target = %input.target,
                    running,
                    exit_code = fetch.exit_code,
                    public_session_id = %started.public_session_id,
                    total_bytes = fetch.total_bytes,
                    "exec command streamed"
                );
                if !running {
                    state
                        .remove_exec_session(&started.public_session_id)
                        .await?;
                }
                return Ok(output);
            }
        }
        let record = state
            .register_exec_session(
                &input.target,
                &start.daemon_session_id,
                &daemon_instance_id,
                &session_command,
            )
            .await?;
        admission.commit_slot();
        registered_session_id = Some(record.session_id);
    }

    let session_id = registered_session_id;
    let output = response.output().clone();

    tracing::info!(
        tool = "exec_command",
        target = %input.target,
        running = output.running,
        exit_code = output.exit_code,
        public_session_id = session_id.as_deref().unwrap_or("-"),
        daemon_instance_id = %output.daemon_instance_id,
        "exec command completed"
    );

    exec_command_output(
        input.target,
        session_command,
        response,
        session_id,
        admission
            .evicted_session_ids
            .iter()
            .map(|session_id| ExecWarning::session_evicted(session_id))
            .collect(),
    )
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
    if let Some(view) = state.exec_view(&input.session_id).await {
        return write_stdin_streamed(state, input, view).await;
    }

    let written = state
        .write_exec_session(
            &input.session_id,
            input.target.as_deref(),
            input.chars.unwrap_or_default(),
            input.yield_time_ms,
            input.max_output_tokens,
            input.pty_size,
        )
        .await?;
    validate_exec_response(&written.response)?;

    let completion =
        write_stdin_output(written.record, written.response, written.public_session_id)?;
    if !completion.running {
        let _ = state.remove_exec_session(&input.session_id).await;
    }
    Ok(completion)
}

async fn write_stdin_streamed(
    state: &crate::BrokerState,
    input: WriteStdinInput,
    view: std::sync::Arc<crate::exec_transcripts::ExecView>,
) -> anyhow::Result<WriteStdinCompletion> {
    if let Some(target) = &input.target {
        anyhow::ensure!(
            target == &view.target,
            "session does not belong to target `{target}`"
        );
    }
    let chars = input.chars.clone().unwrap_or_default();
    let mut warnings = Vec::new();
    if !chars.is_empty() {
        let written = match state
            .write_exec_session(
                &input.session_id,
                input.target.as_deref(),
                chars.clone(),
                Some(0),
                Some(0),
                input.pty_size,
            )
            .await
        {
            Ok(written) => written,
            Err(error) => {
                let _ = state.remove_exec_session(&input.session_id).await;
                return Err(error);
            }
        };
        validate_exec_response(&written.response)?;
        warnings = written.response.output().warnings.clone();
    }

    let delivered = view.delivered();
    let wait_ms = input.yield_time_ms.unwrap_or(if chars.is_empty() {
        DEFAULT_POLL_WAIT_MS
    } else {
        DEFAULT_INPUT_WAIT_MS
    });
    let wait = Duration::from_millis(wait_ms.min(MAX_WAIT_MS));
    if chars.is_empty() {
        view.wait_for_change(delivered, wait).await;
    } else {
        view.wait_for_change(delivered, INPUT_RELAY_WAIT).await;
    }

    let fetch = view
        .fetch_and_persist(input.max_output_tokens, |offset| {
            state.record_exec_delivered(&input.session_id, offset)
        })
        .await?;
    let running = fetch.running;
    let output = push_output(
        view.target.clone(),
        view.session_command.clone(),
        Some(input.session_id.as_str()),
        &fetch,
        warnings,
    )?;
    if !running {
        state.remove_exec_session(&input.session_id).await?;
    }
    Ok(WriteStdinCompletion {
        output,
        running,
        exit_code: fetch.exit_code,
    })
}

fn exec_command_output(
    target: String,
    session_command: String,
    response: ExecResponse,
    session_id: Option<String>,
    additional_warnings: Vec<ExecWarning>,
) -> anyhow::Result<ToolCallOutput> {
    let response = with_additional_warnings(response, additional_warnings);
    let output = response.output().clone();
    let text = prepend_warning_text(
        format_exec_text(
            Some(session_command.as_str()),
            &response,
            session_id.as_deref(),
        ),
        &output.warnings,
    );
    let (next_offset, total_bytes) = chunk_offsets(&output);
    let status = legacy_status(&output);
    Ok(ToolCallOutput::text_and_structured(
        text,
        serde_json::to_value(CommandToolResult {
            target,
            chunk_id: output.chunk_id,
            wall_time_seconds: output.wall_time_seconds,
            exit_code: output.exit_code,
            session_id,
            session_command: Some(session_command),
            original_token_count: output.original_token_count,
            output: output.output,
            status,
            output_path: None,
            next_offset,
            total_bytes,
            gap: false,
            earliest_offset: 0,
            warnings: output.warnings,
        })?,
    ))
}

fn with_additional_warnings(
    response: ExecResponse,
    additional_warnings: Vec<ExecWarning>,
) -> ExecResponse {
    match response {
        ExecResponse::Running(mut response) => {
            response.output.warnings.extend(additional_warnings);
            ExecResponse::Running(response)
        }
        ExecResponse::Completed(mut response) => {
            response.output.warnings.extend(additional_warnings);
            ExecResponse::Completed(response)
        }
    }
}

fn write_stdin_output(
    record: crate::session_store::SessionRecord,
    response: ExecResponse,
    session_id: Option<String>,
) -> anyhow::Result<WriteStdinCompletion> {
    let output = response.output().clone();
    let text = prepend_warning_text(
        format_exec_text(
            Some(record.session_command.as_str()),
            &response,
            session_id.as_deref(),
        ),
        &output.warnings,
    );
    let (next_offset, total_bytes) = chunk_offsets(&output);
    let status = legacy_status(&output);
    let result = CommandToolResult {
        target: record.target,
        chunk_id: output.chunk_id,
        wall_time_seconds: output.wall_time_seconds,
        exit_code: output.exit_code,
        session_id,
        session_command: Some(record.session_command),
        original_token_count: output.original_token_count,
        output: output.output,
        status,
        output_path: None,
        next_offset,
        total_bytes,
        gap: false,
        earliest_offset: 0,
        warnings: output.warnings,
    };
    Ok(WriteStdinCompletion {
        running: result.session_id.is_some(),
        exit_code: result.exit_code,
        output: ToolCallOutput::text_and_structured(text, serde_json::to_value(result)?),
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

fn chunk_offsets(output: &ExecOutputResponse) -> (u64, u64) {
    let len = output.output.len() as u64;
    (len, len)
}

fn legacy_status(output: &ExecOutputResponse) -> String {
    if output.exit_code.is_some() {
        "exited".to_string()
    } else {
        "running".to_string()
    }
}

fn new_chunk_id() -> String {
    let id = uuid::Uuid::new_v4().simple().to_string();
    id[..6].to_string()
}

fn exec_start_response(response: ExecResponse) -> anyhow::Result<ExecStartResponse> {
    match response {
        ExecResponse::Running(ExecRunningResponse {
            daemon_session_id,
            output,
        }) => Ok(ExecStartResponse {
            daemon_session_id: daemon_session_id.clone(),
            response: ExecResponse::Running(ExecRunningResponse {
                daemon_session_id,
                output,
            }),
        }),
        ExecResponse::Completed(_) => Err(anyhow::anyhow!(
            "daemon returned malformed exec response: running response missing daemon_session_id"
        )),
    }
}

fn validate_exec_response(response: &ExecResponse) -> anyhow::Result<()> {
    match response {
        ExecResponse::Running(ExecRunningResponse { output, .. }) => {
            validate_running_output(output)
        }
        ExecResponse::Completed(ExecCompletedResponse { output }) => {
            validate_completed_output(output)
        }
    }
}

fn validate_running_output(response: &ExecOutputResponse) -> anyhow::Result<()> {
    anyhow::ensure!(
        response.exit_code.is_none(),
        "daemon returned malformed exec response: running response unexpectedly included exit_code"
    );
    Ok(())
}

fn validate_completed_output(response: &ExecOutputResponse) -> anyhow::Result<()> {
    anyhow::ensure!(
        response.exit_code.is_some(),
        "daemon returned malformed exec response: completed response missing exit_code"
    );
    Ok(())
}
