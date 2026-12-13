//! CLI attachment over an existing MCP peer. The exec observer still owns capture.

use std::sync::Mutex;
use std::time::Duration;

use anyhow::Context;
use remote_exec_proto::error::Error;
use remote_exec_proto::rpc::{ExecPtySize, ExecStartRequest, ExecWarning, RpcErrorCode};
use rmcp::model::{CustomRequest, CustomResult, ErrorCode, ErrorData, ServerRequest};
use rmcp::service::{Peer, PeerRequestOptions, RequestContext, ServiceError};
use rmcp::{RoleClient, RoleServer};
use serde::{Deserialize, Serialize};
use tokio_util::sync::CancellationToken;

pub(crate) const STREAM_METHOD: &str = "remote-exec/exec/stream";
pub(crate) const EVENT_METHOD: &str = "remote-exec/exec/event";
pub(crate) const INPUT_METHOD: &str = "remote-exec/exec/input";
pub(crate) const INPUT_BYTES: usize = 8 * 1024;
const CHUNK_BYTES: usize = 64 * 1024;
const DELIVERY_TIMEOUT: Duration = Duration::from_secs(15);
const IDLE_PROBE: Duration = Duration::from_secs(30);

#[derive(Debug, Serialize, Deserialize)]
#[serde(tag = "action", rename_all = "snake_case")]
pub enum StreamExec {
    Start {
        target: String,
        request: ExecStartRequest,
    },
    Attach {
        target: Option<String>,
        session_id: String,
    },
}

#[derive(Debug, Serialize, Deserialize)]
#[serde(tag = "event", rename_all = "snake_case")]
pub(crate) enum Event {
    Probe,
    Ready {
        session_id: String,
        is_pty: bool,
        warnings: Vec<ExecWarning>,
    },
    Output {
        text: String,
    },
    Finished {
        exit_code: Option<i32>,
        error: Option<Error>,
    },
}

#[derive(Debug, Serialize, Deserialize)]
pub(crate) struct Input {
    pub(crate) session_id: String,
    pub(crate) chars: String,
    pub(crate) size: Option<ExecPtySize>,
}

#[derive(Default)]
pub(crate) struct Attachment {
    active_session: Mutex<Option<String>>,
    stream: tokio::sync::Mutex<()>,
}

impl Attachment {
    fn attach(&self, session_id: &str) -> Attached<'_> {
        *self.active_session.lock().unwrap() = Some(session_id.to_owned());
        Attached(self)
    }
}

struct Attached<'a>(&'a Attachment);

impl Drop for Attached<'_> {
    fn drop(&mut self) {
        *self.0.active_session.lock().unwrap() = None;
    }
}

pub(crate) fn params<T: serde::de::DeserializeOwned>(
    request: CustomRequest,
) -> Result<T, ErrorData> {
    serde_json::from_value(request.params.unwrap_or_default())
        .map_err(|error| ErrorData::new(ErrorCode::INVALID_PARAMS, error.to_string(), None))
}

fn mcp_error(error: anyhow::Error) -> ErrorData {
    let error = crate::error_context::domain_error(&error)
        .map(crate::error_context::render)
        .unwrap_or_else(|| Error::new(RpcErrorCode::Internal, format!("{error:#}")));
    ErrorData::new(
        ErrorCode::INTERNAL_ERROR,
        error.render_text(),
        serde_json::to_value(error).ok(),
    )
}

pub(crate) async fn serve(
    state: &crate::BrokerState,
    attachment: &Attachment,
    request: CustomRequest,
    context: RequestContext<RoleServer>,
) -> Result<CustomResult, ErrorData> {
    if context
        .extensions
        .get::<axum::http::request::Parts>()
        .is_some_and(|parts| !parts.headers.contains_key("mcp-session-id"))
    {
        return Err(ErrorData::new(
            ErrorCode::INVALID_REQUEST,
            "exec streaming requires stateful MCP HTTP",
            None,
        ));
    }
    let request = params(request)?;
    tokio::select! {
        biased;
        _ = context.ct.cancelled() => Err(ErrorData::new(ErrorCode(-32800), "exec streaming detached", None)),
        result = stream(state, attachment, &context.peer, request) => {
            result.map(|()| CustomResult(serde_json::json!({"stream_finished": true}))).map_err(mcp_error)
        }
    }
}

async fn stream(
    state: &crate::BrokerState,
    attachment: &Attachment,
    peer: &Peer<RoleServer>,
    request: StreamExec,
) -> anyhow::Result<()> {
    let _stream = attachment
        .stream
        .try_lock()
        .context("MCP connection already has an exec stream")?;
    // The HTTP GET starts in parallel with the first POST. A probe sent too
    // early can miss that GET. Retry only this side-effect-free event.
    let mut attempts = 0;
    loop {
        match send(peer, Event::Probe, Duration::from_secs(1)).await {
            Ok(()) => break,
            Err(error)
                if attempts < 2
                    && matches!(
                        error.downcast_ref::<ServiceError>(),
                        Some(ServiceError::Timeout { .. })
                    ) =>
            {
                attempts += 1;
            }
            Err(error) => return Err(error.context("opening MCP output stream")),
        }
    }
    let creation = CancellationToken::new();
    let pending_creation = creation.clone().drop_guard();
    let (view, is_pty, warnings) = match request {
        StreamExec::Start { target, request } => {
            if let Some(workdir) = &request.workdir {
                crate::tools::validate_path(workdir, "workdir")?;
            }
            let is_pty = request.tty;
            let started = state.start_exec_command(target, request, creation).await?;
            (started.view, is_pty, started.warnings)
        }
        StreamExec::Attach { target, session_id } => {
            let record = state
                .record_exec_use(&session_id, target.as_deref(), false)
                .await?;
            let view = state
                .exec_view_for_record(&record, false)
                .await?
                .context("exec output is temporarily unavailable")?;
            (view, record.is_pty, Vec::new())
        }
    };
    let _delivery = view.stream_access()?;
    let _attached = attachment.attach(&view.public_session_id);
    send(
        peer,
        Event::Ready {
            session_id: view.public_session_id.clone(),
            is_pty,
            warnings,
        },
        DELIVERY_TIMEOUT,
    )
    .await?;
    pending_creation.disarm();

    let mut changes = state.sessions.subscribe();
    let mut cursor = view.delivered();
    let mut next_probe = tokio::time::Instant::now() + IDLE_PROBE;
    loop {
        let record = state
            .sessions
            .snapshot(&view.public_session_id)
            .with_context(|| {
                format!("session {} is no longer available", view.public_session_id)
            })?;
        if cursor < record.captured_through {
            let (next, text) = view
                .stream_chunk(cursor, record.captured_through, CHUNK_BYTES)
                .await?;
            send(peer, Event::Output { text }, DELIVERY_TIMEOUT).await?;
            view.publish_delivery(next, false);
            cursor = next;
            next_probe = tokio::time::Instant::now() + IDLE_PROBE;
        } else if let Some(completion) = record.completion {
            let (_, exit_code, error, _) = crate::exec_transcripts::projection(Some(&completion));
            send(
                peer,
                Event::Finished {
                    exit_code,
                    error: error.map(crate::error_context::render),
                },
                DELIVERY_TIMEOUT,
            )
            .await?;
            view.publish_delivery(cursor, true);
            return Ok(());
        } else if tokio::time::timeout_at(next_probe, changes.changed())
            .await
            .is_err()
        {
            send(peer, Event::Probe, DELIVERY_TIMEOUT).await?;
            next_probe = tokio::time::Instant::now() + IDLE_PROBE;
        }
    }
}

pub(crate) async fn input(
    state: &crate::BrokerState,
    attachment: &Attachment,
    request: CustomRequest,
) -> Result<CustomResult, ErrorData> {
    let input: Input = params(request)?;
    if attachment.active_session.lock().unwrap().as_deref() != Some(input.session_id.as_str()) {
        return Err(ErrorData::new(
            ErrorCode::INVALID_PARAMS,
            "exec stream is not attached to this session",
            None,
        ));
    }
    if input.chars.len() > INPUT_BYTES || (input.chars.is_empty() && input.size.is_none()) {
        return Err(ErrorData::new(
            ErrorCode::INVALID_PARAMS,
            "invalid exec stream input batch",
            None,
        ));
    }
    let owner = state.owned_worker_state();
    let result = state
        .run_owned_work(async move {
            let record = owner.record_exec_use(&input.session_id, None, true).await?;
            if !record.is_pty
                && (input.size.is_some()
                    || !crate::state::is_non_pty_interrupt_command(&input.chars))
            {
                return Err(Error::new(RpcErrorCode::InvalidNonPtyInput, "").into());
            }
            owner
                .write_exec_session(&record, input.chars, input.size)
                .await
        })
        .await
        .map_err(mcp_error)?;
    Ok(CustomResult(
        serde_json::json!({"warnings": result.warnings}),
    ))
}

pub(crate) async fn send_input(
    peer: &Peer<RoleClient>,
    input: Input,
) -> anyhow::Result<Vec<ExecWarning>> {
    let response = peer
        .send_request(rmcp::model::ClientRequest::CustomRequest(
            CustomRequest::new(INPUT_METHOD, Some(serde_json::to_value(input)?)),
        ))
        .await?;
    let rmcp::model::ServerResult::CustomResult(CustomResult(value)) = response else {
        anyhow::bail!("unexpected response to exec input");
    };
    #[derive(Deserialize)]
    struct InputResult {
        warnings: Vec<ExecWarning>,
    }
    Ok(serde_json::from_value::<InputResult>(value)?.warnings)
}

async fn send(peer: &Peer<RoleServer>, event: Event, timeout: Duration) -> anyhow::Result<()> {
    let request = ServerRequest::CustomRequest(CustomRequest::new(
        EVENT_METHOD,
        Some(serde_json::to_value(event)?),
    ));
    let result = tokio::time::timeout(
        timeout,
        peer.send_request_with_option(request, PeerRequestOptions::with_timeout(timeout)),
    )
    .await??;
    let response = result.await_response().await?;
    anyhow::ensure!(
        matches!(response, rmcp::model::ClientResult::CustomResult(CustomResult(value)) if value["received"] == true),
        "CLI did not acknowledge the stream event"
    );
    Ok(())
}

pub(crate) fn request(request: StreamExec) -> anyhow::Result<rmcp::model::ClientRequest> {
    Ok(rmcp::model::ClientRequest::CustomRequest(
        CustomRequest::new(STREAM_METHOD, Some(serde_json::to_value(request)?)),
    ))
}

pub(crate) struct Delivery {
    pub(crate) event: Event,
    pub(crate) reply: tokio::sync::oneshot::Sender<()>,
}

pub(crate) async fn receive(
    sender: &tokio::sync::mpsc::Sender<Delivery>,
    request: CustomRequest,
    context: RequestContext<RoleClient>,
) -> Result<CustomResult, ErrorData> {
    let event = params(request)?;
    if matches!(event, Event::Probe) {
        return Ok(CustomResult(serde_json::json!({"received": true})));
    }
    let (reply, ack) = tokio::sync::oneshot::channel();
    let detached = || ErrorData::new(ErrorCode(-32800), "CLI detached", None);
    tokio::select! {
        _ = context.ct.cancelled() => Err(detached()),
        result = async {
            sender.send(Delivery { event, reply }).await.map_err(|_| detached())?;
            ack.await.map_err(|_| detached())
        } => result.map(|()| CustomResult(serde_json::json!({"received": true}))),
    }
}
