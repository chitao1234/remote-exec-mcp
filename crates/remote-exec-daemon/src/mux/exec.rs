//! Pushed exec session output streams.

use std::sync::Arc;

use remote_exec_host::exec::session::{SessionEvent, SessionExit};
use remote_exec_mux::{MuxError, MuxStream, flush_frame, read_frame, write_error, write_json};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    ExecAck, ExecAttach, ExecExit, ExecOutputChunk, GapInfo, GapReason, OutputStream, ReplayInfo,
};
use tokio::io::AsyncWriteExt;
use tokio_util::sync::CancellationToken;

use crate::AppState;

/// This task is registered with the host runtime before creating a process, so
/// dropping the connection dispatcher cannot interrupt provisional cleanup.
pub(crate) async fn serve_start(
    mut stream: MuxStream,
    body: &[u8],
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
    request_timeout: std::time::Duration,
) {
    let request = match serde_json::from_slice(body) {
        Ok(request) => request,
        Err(error) => {
            reject(
                &mut stream,
                RpcErrorCode::BadRequest,
                &format!("invalid exec start: {error}"),
            )
            .await;
            return;
        }
    };
    let deadline = tokio::time::Instant::now() + request_timeout;
    let creation = super::rpc::start_session(&state, request, &ownership, &broker_id);
    let (response, creation_interest) = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = tokio::time::timeout_at(deadline, creation) => match result {
            Ok(Ok(response)) => response,
            Ok(Err(error)) => { let _ = write_error(&mut stream, &error).await; return; }
            Err(_) => { reject(&mut stream, RpcErrorCode::RequestTimeout, "exec start timed out").await; return; }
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
        write_json(&mut stream, MessageKind::ExecStartResponse, &response).await?;
        let (kind, body) = read_frame(&mut stream).await?;
        if kind != MessageKind::ExecAck {
            return Err(MuxError::Protocol(
                "exec start requires a takeover acknowledgement".into(),
            ));
        }
        let ack: ExecAck = serde_json::from_slice(&body)?;
        if ack.terminal || ack.caller_fetch || ack.through_offset != 0 {
            return Err(MuxError::Protocol(
                "invalid exec start acknowledgement".into(),
            ));
        }
        Ok::<_, MuxError>(())
    };
    let accepted = tokio::select! {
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
        ExecAttach {
            daemon_session_id: session_id,
            from_offset: 0,
        },
        output,
        attachment,
        state,
        cancel,
        ownership,
    )
    .await;
}

/// Serve one `ExecAttach` stream: replay window state, then live output.
pub(crate) async fn serve_attach(
    mut stream: MuxStream,
    attach: ExecAttach,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
) {
    match ownership.session_owner(&attach.daemon_session_id) {
        None => {
            reject(
                &mut stream,
                RpcErrorCode::UnknownSession,
                "Unknown daemon session",
            )
            .await;
            return;
        }
        Some(owner) if owner != broker_id => {
            reject(
                &mut stream,
                RpcErrorCode::Unauthorized,
                "session belongs to another broker",
            )
            .await;
            return;
        }
        Some(_) => {}
    }
    let Some(output) = state.session_output(&attach.daemon_session_id).await else {
        reject(
            &mut stream,
            RpcErrorCode::UnknownSession,
            "Unknown daemon session",
        )
        .await;
        return;
    };
    let Some(attachment) = output.attach() else {
        reject(
            &mut stream,
            RpcErrorCode::DaemonBusy,
            "session source cleanup is still in progress",
        )
        .await;
        return;
    };

    serve_output(stream, attach, output, attachment, state, cancel, ownership).await;
}

async fn serve_output(
    stream: MuxStream,
    attach: ExecAttach,
    output: remote_exec_host::exec::session::SessionOutput,
    attachment: remote_exec_host::exec::session::SessionAttachment,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
) {
    use remote_exec_mux::FrameWrite;
    let (mut reader, mut writer) = stream.into_split();
    let mut tail = output.tail(attachment, attach.from_offset);
    let mut pending = None;
    let mut exit_sent = false;
    let mut input_closed = false;
    let mut terminal_ack = None;
    loop {
        if exit_sent && input_closed {
            break;
        }
        if exit_sent && terminal_ack.is_some() {
            drop(tail);
            let retired_ownership = ownership.clone();
            if state
                .retire_exec_session(&attach.daemon_session_id, move |id| {
                    retired_ownership.release_session(id);
                })
                .await
                .is_err()
            {
                return;
            }
            let retired = ExecAck {
                through_offset: output.state().total_bytes,
                terminal: true,
                caller_fetch: false,
            };
            tokio::select! {
                _ = cancel.cancelled() => {},
                _ = write_json(&mut writer, MessageKind::ExecAck, &retired) => {},
            }
            let _ = writer.shutdown().await;
            return;
        }
        tokio::select! {
            _ = cancel.cancelled() => break,
            _ = output.cancelled() => break,
            frame = read_frame(&mut reader), if !input_closed => {
                let body = match frame {
                    Ok((MessageKind::ExecAck, body)) => body,
                    Err(remote_exec_mux::FrameError::Eof) => { input_closed = true; continue; }
                    _ => break,
                };
                let Ok(ack) = serde_json::from_slice::<ExecAck>(&body) else { break; };
                let snapshot = output.state();
                if ack.through_offset > snapshot.total_bytes { break; }
                output.acknowledge(ack.through_offset).await;
                if ack.caller_fetch {
                    state.touch_exec_session(&attach.daemon_session_id).await;
                }
                if ack.terminal {
                    if !snapshot.finished() || ack.through_offset != snapshot.total_bytes { break; }
                    terminal_ack = Some(ack);
                }
            }
            result = flush_frame(&mut writer), if pending.is_some() => {
                if result.is_err() { break; }
                match pending.take() {
                    Some(MessageKind::ExecExit) => exit_sent = true,
                    Some(MessageKind::Error) => break,
                    _ => {},
                }
            }
            event = tail.recv(), if pending.is_none() && !exit_sent => {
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
    if output.capture_error().is_some()
        || matches!(output.state().outcome, Some(Ok(SessionExit::Unknown)))
    {
        // A failed source cannot be repaired by reattaching. Cleanup belongs to
        // this accepted stream owner and needs no terminal output ACK.
        state.abandon_exec_session(&attach.daemon_session_id).await;
        ownership.release_session(&attach.daemon_session_id);
        let _ = writer.shutdown().await;
    }
}

async fn reject(stream: &mut MuxStream, code: RpcErrorCode, message: &str) {
    let error = DomainError::new(code, message);
    let _ = write_error(stream, &error).await;
    let _ = stream.shutdown().await;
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
        SessionEvent::Output { seq, text } => Ok((
            MessageKind::ExecOutputChunk,
            serde_json::to_vec(&ExecOutputChunk {
                seq,
                stream: OutputStream::Stdout,
                text,
            })?,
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
        SessionEvent::Exit { exit, wall_time_ms } => {
            let (code, signal) = match exit {
                SessionExit::Exited(code) => (code, None),
                SessionExit::Signaled(signal) => (0, Some(signal)),
                SessionExit::Unknown => {
                    return encode_event(SessionEvent::Error(
                        DomainError::internal(
                            RpcErrorCode::Internal,
                            "the host could not determine the process exit status",
                        )
                        .with_operation("exec_capture"),
                    ));
                }
            };
            Ok((
                MessageKind::ExecExit,
                serde_json::to_vec(&ExecExit {
                    code,
                    signal,
                    wall_time_ms,
                })?,
            ))
        }
        SessionEvent::Error(error) => Ok((
            MessageKind::Error,
            serde_json::to_vec(&remote_exec_mux::domain_to_wire(&error))?,
        )),
    }
}

fn map_gap(gap: remote_exec_host::exec::replay_log::ReplayGap) -> GapInfo {
    GapInfo {
        from_offset: gap.from_offset,
        to_offset: gap.to_offset,
        reason: GapReason::ReplayOverflow,
    }
}
