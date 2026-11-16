//! Pushed exec session output streams.

use std::sync::Arc;

use remote_exec_host::exec::session::SessionEvent;
use remote_exec_mux::{MuxError, MuxStream, StreamAbortGuard, flush_frame, read_frame, write_json};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    ExecControlResponse, ExecOpen, ExecOutputChunk, ExecProgress, ExecRelease, ExecReleaseMode,
    ExecReleased, ExecResume, ExecTakeover, GapInfo, GapReason, ReplayInfo,
};
use tokio_util::sync::CancellationToken;

use crate::AppState;

pub(crate) async fn serve_open(
    stream: MuxStream,
    open: ExecOpen,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
    request_timeout: std::time::Duration,
) {
    match open {
        ExecOpen::Start(request) => {
            serve_start(
                stream,
                request,
                state,
                cancel,
                ownership,
                broker_id,
                request_timeout,
            )
            .await
        }
        ExecOpen::Resume(resume) => {
            serve_resume(stream, resume, state, cancel, ownership, broker_id).await
        }
    }
}

pub(crate) async fn authorize_source(
    state: &Arc<AppState>,
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
    id: &str,
) -> Result<Option<remote_exec_host::exec::session::SessionOutput>, DomainError> {
    let Some(actual_owner) = state.exec_source_owner(id).await else {
        return Ok(None);
    };
    let owner = ownership.owner_token(broker_id)?;
    if owner != actual_owner {
        return Err(DomainError::new(
            RpcErrorCode::Unauthorized,
            "source belongs to another broker resource owner",
        ));
    }
    Ok(state.session_output(id).await)
}

/// Accepted release work is held by the source; cancellation only ends this wait.
pub(crate) async fn serve_release(
    mut stream: MuxStream,
    release: ExecRelease,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
) {
    let mut guard = stream.abort_guard();
    let authorized = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = authorize_source(&state, &ownership, &broker_id, &release.daemon_session_id) => result,
    };
    match authorized {
        Err(error) => {
            let _ = guard.reject_ref(&mut stream, &error).await;
            return;
        }
        Ok(None) => {}
        Ok(Some(_)) => {}
    }
    let offset = match release.mode {
        ExecReleaseMode::Committed(offset) => Some(offset),
        ExecReleaseMode::Abandon(_) => None,
    };
    let retired_ownership = ownership.clone();
    let retirement = state.begin_exec_release(&release.daemon_session_id, offset, move |id| {
        retired_ownership.release_session(id)
    });
    let receipt = match tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = retirement => result,
    } {
        Ok(receipt) => receipt,
        Err(error) => {
            reject(
                &mut guard,
                &mut stream,
                RpcErrorCode::BadRequest,
                &error.to_string(),
            )
            .await;
            return;
        }
    };
    if let Some(receipt) = receipt {
        tokio::select! {
            biased;
            _ = cancel.cancelled() => return,
            _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
            _ = receipt.wait() => {},
        }
    }
    if write_json(&mut stream, MessageKind::ExecReleased, &ExecReleased {})
        .await
        .is_err()
    {
        return;
    }
    let _ = guard.finish_ref(&mut stream).await;
}

/// This task is registered with the host runtime before creating a process, so
/// dropping the connection dispatcher cannot interrupt provisional cleanup.
async fn serve_start(
    mut stream: MuxStream,
    request: remote_exec_proto::rpc::ExecStartRequest,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
    request_timeout: std::time::Duration,
) {
    let mut guard = stream.abort_guard();
    let deadline = tokio::time::Instant::now() + request_timeout;
    let creation = super::rpc::start_session(&state, request, &ownership, &broker_id);
    let (response, creation_interest) = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = tokio::time::timeout_at(deadline, creation) => match result {
            Ok(Ok(response)) => response,
            Ok(Err(error)) => { let _ = guard.reject_ref(&mut stream, &error).await; return; }
            Err(_) => { reject(&mut guard, &mut stream, RpcErrorCode::RequestTimeout, "exec start timed out").await; return; }
        }
    };
    let session_id = response.daemon_session_id.clone();
    let Some(output) = state.session_output(&session_id).await else {
        ownership.release_session(&session_id);
        return;
    };
    let Some(attachment) = output.attach() else {
        state.abandon_exec_session(&session_id).await;
        ownership.release_session(&session_id);
        return;
    };
    let handoff = async {
        write_json(&mut stream, MessageKind::ExecOpened, &response).await?;
        let (kind, body) = read_frame(&mut stream).await?;
        if kind != MessageKind::ExecTakeover {
            return Err(MuxError::Protocol(
                "exec start requires a takeover acknowledgement".into(),
            ));
        }
        let _: ExecTakeover = serde_json::from_slice(&body)?;
        Ok::<_, MuxError>(())
    };
    let accepted = tokio::select! {
        biased;
        _ = cancel.cancelled() => false,
        result = tokio::time::timeout_at(deadline, handoff) => matches!(result, Ok(Ok(()))),
    };
    if !accepted {
        drop(attachment);
        state.abandon_exec_session(&session_id).await;
        ownership.release_session(&session_id);
        return;
    }
    drop(creation_interest);
    serve_output(
        stream,
        ExecResume {
            daemon_session_id: session_id,
            from_offset: 0,
        },
        output,
        attachment,
        cancel,
        guard,
    )
    .await;
}

/// Resume an output stream: replay window state, then live output.
async fn serve_resume(
    mut stream: MuxStream,
    attach: ExecResume,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
) {
    let mut guard = stream.abort_guard();
    let authorized = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = authorize_source(&state, &ownership, &broker_id, &attach.daemon_session_id) => result,
    };
    let output = match authorized {
        Ok(Some(output)) => output,
        Ok(None) => {
            reject(
                &mut guard,
                &mut stream,
                RpcErrorCode::UnknownSession,
                "Unknown daemon session",
            )
            .await;
            return;
        }
        Err(error) => {
            let _ = guard.reject_ref(&mut stream, &error).await;
            return;
        }
    };
    if cancel.is_cancelled() || stream.get_ref().get_ref().is_closed() {
        return;
    }
    let Some(attachment) = output.attach() else {
        reject(
            &mut guard,
            &mut stream,
            RpcErrorCode::DaemonBusy,
            "session source cleanup is still in progress",
        )
        .await;
        return;
    };

    let response = ExecControlResponse {
        daemon_session_id: attach.daemon_session_id.clone(),
        daemon_instance_id: state.daemon_instance_id().to_string(),
        warnings: Vec::new(),
    };
    if write_json(&mut stream, MessageKind::ExecOpened, &response)
        .await
        .is_err()
    {
        return;
    }
    serve_output(stream, attach, output, attachment, cancel, guard).await;
}

async fn serve_output(
    stream: MuxStream,
    attach: ExecResume,
    output: remote_exec_host::exec::session::SessionOutput,
    attachment: remote_exec_host::exec::session::SessionAttachment,
    cancel: CancellationToken,
    mut guard: StreamAbortGuard,
) {
    use remote_exec_mux::FrameWrite;
    let (mut reader, mut writer) = stream.into_split();
    let mut tail = output.tail(attachment, attach.from_offset);
    let mut pending = None;
    let mut input_closed = false;
    loop {
        tokio::select! {
            _ = cancel.cancelled() => break,
            _ = output.cancelled() => break,
            frame = read_frame(&mut reader), if !input_closed => {
                match frame {
                    Ok((MessageKind::ExecProgress, body)) => {
                        let Ok(progress) = serde_json::from_slice::<ExecProgress>(&body) else { break; };
                        if progress.through_offset > output.state().total_bytes { break; }
                        output.acknowledge(progress.through_offset).await;
                    }
                    Err(remote_exec_mux::FrameError::Eof) => input_closed = true,
                    _ => break,
                }
            }
            result = flush_frame(&mut writer), if pending.is_some() => {
                if result.is_err() { break; }
                if matches!(pending.take(), Some(MessageKind::ExecTerminal | MessageKind::ExecReadFailure)) {
                    let _ = guard.finish_ref(&mut writer).await;
                    return;
                }
            }
            event = tail.recv(), if pending.is_none() => {
                let Some(event) = event else { break; };
                let (kind, body) = match encode_event(event) {
                    Ok(frame) => frame,
                    Err(_) => break,
                };
                if writer.enqueue_frame(kind, &body).is_err() { break; }
                pending = Some(kind);
            }
        }
    }
    drop(tail);
}

async fn reject(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    code: RpcErrorCode,
    message: &str,
) {
    let error = DomainError::new(code, message);
    let _ = guard.reject_ref(stream, &error).await;
}

fn encode_event(event: SessionEvent) -> Result<(MessageKind, Vec<u8>), serde_json::Error> {
    match event {
        SessionEvent::ReplayInfo(snapshot) => Ok((
            MessageKind::ReplayInfo,
            serde_json::to_vec(&ReplayInfo {
                earliest_offset: snapshot.earliest_offset,
                total_bytes: snapshot.total_bytes,
                gaps: snapshot.gaps.into_iter().map(map_gap).collect(),
            })?,
        )),
        SessionEvent::Output { from_offset, text } => Ok((
            MessageKind::ExecOutputChunk,
            serde_json::to_vec(&ExecOutputChunk { from_offset, text })?,
        )),
        SessionEvent::Gap {
            from_offset,
            to_offset,
        } => Ok((
            MessageKind::ExecGap,
            serde_json::to_vec(&GapInfo {
                from_offset,
                to_offset,
                reason: GapReason::ReplayOverflow,
            })?,
        )),
        SessionEvent::Terminal(terminal) => {
            Ok((MessageKind::ExecTerminal, serde_json::to_vec(&terminal)?))
        }
        SessionEvent::ReadFailure(failure) => {
            Ok((MessageKind::ExecReadFailure, serde_json::to_vec(&failure)?))
        }
    }
}

fn map_gap(gap: remote_exec_host::exec::replay_log::ReplayGap) -> GapInfo {
    GapInfo {
        from_offset: gap.from_offset,
        to_offset: gap.to_offset,
        reason: GapReason::ReplayOverflow,
    }
}
