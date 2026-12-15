//! CLI attachment over an existing MCP peer. The exec observer still owns capture.

use std::collections::HashMap;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use anyhow::Context;
use remote_exec_proto::error::Error;
use remote_exec_proto::rpc::{ExecPtySize, ExecStartRequest, ExecWarning, RpcErrorCode};
use rmcp::model::{
    CustomNotification, CustomRequest, CustomResult, ErrorCode, ErrorData, ServerNotification,
};
use rmcp::service::{Peer, RequestContext};
use rmcp::{RoleClient, RoleServer};
use serde::{Deserialize, Serialize};
use tokio_util::sync::CancellationToken;

pub(crate) const STREAM_METHOD: &str = "remote-exec/exec/stream";
pub(crate) const EVENT_METHOD: &str = "remote-exec/exec/event";
pub(crate) const INPUT_METHOD: &str = "remote-exec/exec/input";
pub(crate) const ACK_METHOD: &str = "remote-exec/exec/ack";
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
        attachment_token: String,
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
pub(crate) struct StreamNotification {
    pub(crate) delivery_id: u64,
    pub(crate) event: Event,
}

#[derive(Debug, Serialize, Deserialize)]
pub(crate) struct Ack {
    pub(crate) session_id: String,
    pub(crate) attachment_token: String,
    pub(crate) delivery_id: u64,
}

#[derive(Debug, Serialize, Deserialize)]
pub(crate) struct Input {
    pub(crate) session_id: String,
    pub(crate) attachment_token: String,
    pub(crate) chars: String,
    pub(crate) size: Option<ExecPtySize>,
}

#[derive(Default)]
pub(crate) struct Attachment {
    sessions: Mutex<HashMap<String, Arc<SessionAttachment>>>,
}

struct SessionAttachment {
    token: String,
    pending_ack: Mutex<Option<PendingAck>>,
}

struct PendingAck {
    delivery_id: u64,
    sender: tokio::sync::oneshot::Sender<()>,
}

impl Attachment {
    fn attach(&self, session_id: &str, token: &str) -> anyhow::Result<Attached<'_>> {
        let session = Arc::new(SessionAttachment {
            token: token.to_owned(),
            pending_ack: Mutex::new(None),
        });
        let mut sessions = self.sessions.lock().unwrap();
        anyhow::ensure!(
            !sessions.contains_key(session_id),
            "exec session already has a streaming consumer"
        );
        sessions.insert(session_id.to_owned(), session.clone());
        Ok(Attached {
            attachment: self,
            session_id: session_id.to_owned(),
            session,
        })
    }

    fn acknowledge(&self, ack: Ack) -> Result<(), ErrorData> {
        self.find_session(&ack.session_id, &ack.attachment_token)?
            .acknowledge(ack.delivery_id)
    }

    fn find_session(
        &self,
        session_id: &str,
        token: &str,
    ) -> Result<Arc<SessionAttachment>, ErrorData> {
        match self.sessions.lock().unwrap().get(session_id).cloned() {
            Some(session) if session.token == token => Ok(session),
            _ => Err(ErrorData::new(
                ErrorCode::INVALID_PARAMS,
                "exec stream is not attached to this session",
                None,
            )),
        }
    }

    fn is_attached(&self, session_id: &str, token: &str) -> bool {
        self.find_session(session_id, token).is_ok()
    }
}

impl SessionAttachment {
    fn begin_delivery(
        &self,
        delivery_id: u64,
        sender: tokio::sync::oneshot::Sender<()>,
    ) -> anyhow::Result<()> {
        let mut pending_ack = self.pending_ack.lock().unwrap();
        anyhow::ensure!(
            pending_ack.is_none(),
            "exec session already has an unacknowledged event"
        );
        *pending_ack = Some(PendingAck {
            delivery_id,
            sender,
        });
        Ok(())
    }

    fn acknowledge(&self, delivery_id: u64) -> Result<(), ErrorData> {
        let mut pending_ack = self.pending_ack.lock().unwrap();
        if pending_ack
            .as_ref()
            .is_none_or(|pending| pending.delivery_id != delivery_id)
        {
            return Err(ErrorData::new(
                ErrorCode::INVALID_PARAMS,
                "exec stream acknowledgement does not match the pending event",
                None,
            ));
        }
        if let Some(pending) = pending_ack.take() {
            let _ = pending.sender.send(());
        }
        Ok(())
    }

    fn clear_delivery(&self, delivery_id: u64) {
        let mut pending_ack = self.pending_ack.lock().unwrap();
        if pending_ack
            .as_ref()
            .is_some_and(|pending| pending.delivery_id == delivery_id)
        {
            pending_ack.take();
        }
    }
}

struct Attached<'a> {
    attachment: &'a Attachment,
    session_id: String,
    session: Arc<SessionAttachment>,
}

impl Drop for Attached<'_> {
    fn drop(&mut self) {
        self.session.pending_ack.lock().unwrap().take();
        let mut sessions = self.attachment.sessions.lock().unwrap();
        if sessions
            .get(&self.session_id)
            .is_some_and(|session| Arc::ptr_eq(session, &self.session))
        {
            sessions.remove(&self.session_id);
        }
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
    let request = params(request)?;
    if !context
        .protocol_version()
        .is_some_and(|version| version >= rmcp::model::ProtocolVersion::V_2026_07_28)
    {
        return Err(ErrorData::new(
            ErrorCode::INVALID_REQUEST,
            "CLI exec streaming requires MCP protocol 2026-07-28 or newer",
            None,
        ));
    }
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
    let mut delivery_id = 0;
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
    let attachment_token = uuid::Uuid::new_v4().to_string();
    let _attached = attachment.attach(&view.public_session_id, &attachment_token)?;
    deliver(
        attachment,
        peer,
        &view.public_session_id,
        &attachment_token,
        delivery_id,
        Event::Ready {
            session_id: view.public_session_id.clone(),
            attachment_token: attachment_token.clone(),
            is_pty,
            warnings,
        },
        DELIVERY_TIMEOUT,
    )
    .await?;
    delivery_id += 1;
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
            deliver(
                attachment,
                peer,
                &view.public_session_id,
                &attachment_token,
                delivery_id,
                Event::Output { text },
                DELIVERY_TIMEOUT,
            )
            .await?;
            delivery_id += 1;
            view.publish_delivery(next, false);
            cursor = next;
            next_probe = tokio::time::Instant::now() + IDLE_PROBE;
        } else if let Some(completion) = record.completion {
            let (_, exit_code, error, _) = crate::exec_transcripts::projection(Some(&completion));
            deliver(
                attachment,
                peer,
                &view.public_session_id,
                &attachment_token,
                delivery_id,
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
            deliver(
                attachment,
                peer,
                &view.public_session_id,
                &attachment_token,
                delivery_id,
                Event::Probe,
                DELIVERY_TIMEOUT,
            )
            .await?;
            delivery_id += 1;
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
    if !attachment.is_attached(&input.session_id, &input.attachment_token) {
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

pub(crate) fn acknowledge(
    attachment: &Attachment,
    request: CustomRequest,
) -> Result<CustomResult, ErrorData> {
    let ack: Ack = params(request)?;
    attachment.acknowledge(ack)?;
    Ok(CustomResult(serde_json::json!({"acknowledged": true})))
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

pub(crate) async fn send_ack(
    peer: &Peer<RoleClient>,
    session_id: String,
    attachment_token: String,
    delivery_id: u64,
) -> anyhow::Result<()> {
    let request = CustomRequest::new(
        ACK_METHOD,
        Some(serde_json::to_value(Ack {
            session_id,
            attachment_token,
            delivery_id,
        })?),
    );
    let response = peer
        .send_request(rmcp::model::ClientRequest::CustomRequest(request))
        .await?;
    anyhow::ensure!(
        matches!(response, rmcp::model::ServerResult::CustomResult(CustomResult(value)) if value["acknowledged"] == true),
        "broker did not acknowledge exec output"
    );
    Ok(())
}

async fn deliver(
    attachment: &Attachment,
    peer: &Peer<RoleServer>,
    session_id: &str,
    attachment_token: &str,
    delivery_id: u64,
    event: Event,
    timeout: Duration,
) -> anyhow::Result<()> {
    let session = attachment.find_session(session_id, attachment_token)?;
    let (sender, receiver) = tokio::sync::oneshot::channel();
    session.begin_delivery(delivery_id, sender)?;
    let notification = ServerNotification::CustomNotification(CustomNotification::new(
        EVENT_METHOD,
        Some(serde_json::to_value(StreamNotification {
            delivery_id,
            event,
        })?),
    ));
    let result = tokio::time::timeout(timeout, async {
        peer.send_notification(notification).await?;
        receiver
            .await
            .map_err(|_| anyhow::anyhow!("CLI detached before acknowledging exec output"))
    })
    .await;
    session.clear_delivery(delivery_id);
    match result {
        Ok(Ok(())) => Ok(()),
        Ok(Err(error)) => Err(error),
        Err(_) => anyhow::bail!("timed out waiting for CLI to acknowledge exec output"),
    }
}

pub(crate) fn request(request: StreamExec) -> anyhow::Result<rmcp::model::ClientRequest> {
    Ok(rmcp::model::ClientRequest::CustomRequest(
        CustomRequest::new(STREAM_METHOD, Some(serde_json::to_value(request)?)),
    ))
}

pub(crate) struct Delivery {
    pub(crate) event: Event,
    pub(crate) delivery_id: u64,
    pub(crate) reply: tokio::sync::oneshot::Sender<()>,
}

pub(crate) async fn receive_notification(
    sender: &tokio::sync::mpsc::Sender<Delivery>,
    notification: CustomNotification,
) -> anyhow::Result<()> {
    let stream: StreamNotification = serde_json::from_value(
        notification
            .params
            .context("exec stream notification omitted its parameters")?,
    )?;
    let (reply, ack) = tokio::sync::oneshot::channel();
    sender
        .send(Delivery {
            event: stream.event,
            delivery_id: stream.delivery_id,
            reply,
        })
        .await
        .map_err(|_| anyhow::anyhow!("CLI exec stream has closed"))?;
    ack.await
        .map_err(|_| anyhow::anyhow!("CLI stopped consuming exec output"))
}
