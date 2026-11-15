//! Pushed exec session output streams.

use std::sync::Arc;

use remote_exec_host::exec::session::{SessionEvent, SessionExit};
use remote_exec_mux::{MuxError, MuxStream, read_frame, write_error, write_json};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    ExecAck, ExecAttach, ExecExit, ExecOutputChunk, GapInfo, GapReason, OutputStream, ReplayInfo,
};
use tokio::io::AsyncWriteExt;
use tokio_util::sync::CancellationToken;

use crate::AppState;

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
            RpcErrorCode::UnknownSession,
            "Session output is no longer available",
        )
        .await;
        return;
    };

    let (mut reader, mut writer) = stream.into_split();
    let ack_output = output.clone();
    let ack_state = state.clone();
    let ack_ownership = ownership.clone();
    let ack_session_id = attach.daemon_session_id.clone();
    let ack_task = tokio::spawn(async move {
        while let Ok((kind, body)) = read_frame(&mut reader).await {
            if kind == MessageKind::ExecAck {
                if let Ok(ack) = serde_json::from_slice::<ExecAck>(&body) {
                    ack_output.acknowledge(ack.through_offset).await;
                    if ack.caller_fetch {
                        ack_state.touch_exec_session(&ack_session_id).await;
                    }
                    let output_state = ack_output.state();
                    if ack.terminal && output_state.finished() {
                        ack_state.retire_exec_session(&ack_session_id).await;
                        ack_ownership.release_session(&ack_session_id);
                        return Some(ExecAck {
                            through_offset: output_state.total_bytes,
                            terminal: true,
                            caller_fetch: false,
                        });
                    }
                }
            }
        }
        None
    });

    let mut tail = output.tail(attachment, attach.from_offset);
    let result = push_events(&mut writer, &mut tail, &cancel).await;
    drop(tail);
    match result {
        Ok(true) => {
            // Keep the write half open after ExecExit. The final acknowledgement
            // confirms that both the session and its ownership slot are gone.
            if let Ok(Some(retired)) = ack_task.await {
                let _ = write_json(&mut writer, MessageKind::ExecAck, &retired).await;
            }
        }
        Ok(false) => ack_task.abort(),
        Err(error) => {
            ack_task.abort();
            tracing::debug!(
                %error,
                daemon_session_id = %attach.daemon_session_id,
                "exec attach stream ended"
            );
        }
    }
    let _ = writer.shutdown().await;
}

async fn reject(stream: &mut MuxStream, code: RpcErrorCode, message: &str) {
    let error = DomainError::new(code, message);
    let _ = write_error(stream, &error).await;
    let _ = stream.shutdown().await;
}

async fn push_events<W>(
    writer: &mut W,
    tail: &mut remote_exec_host::exec::session::SessionTail,
    cancel: &CancellationToken,
) -> Result<bool, MuxError>
where
    W: remote_exec_mux::FrameWrite + Unpin,
{
    loop {
        let event = tokio::select! {
            _ = cancel.cancelled() => return Ok(false),
            event = tail.recv() => event,
        };
        let Some(event) = event else {
            return Ok(false);
        };
        match event {
            SessionEvent::ReplayInfo(snapshot) => {
                write_json(
                    writer,
                    MessageKind::ReplayInfo,
                    &ReplayInfo {
                        earliest_offset: snapshot.earliest_offset,
                        total_bytes: snapshot.total_bytes,
                        gaps: snapshot.gaps.into_iter().map(map_gap).collect(),
                    },
                )
                .await?;
            }
            SessionEvent::Output { seq, text } => {
                write_json(
                    writer,
                    MessageKind::ExecOutputChunk,
                    &ExecOutputChunk {
                        seq,
                        stream: OutputStream::Stdout,
                        text,
                    },
                )
                .await?;
            }
            SessionEvent::Gap {
                from_offset,
                to_offset,
            } => {
                write_json(
                    writer,
                    MessageKind::ExecGap,
                    &GapInfo {
                        from_offset,
                        to_offset,
                        reason: GapReason::ReplayOverflow,
                    },
                )
                .await?;
            }
            SessionEvent::Exit { exit, wall_time_ms } => {
                let (code, signal) = match exit {
                    SessionExit::Exited(code) => (code, None),
                    SessionExit::Signaled(signal) => (0, Some(signal)),
                    SessionExit::Unknown => (0, None),
                };
                write_json(
                    writer,
                    MessageKind::ExecExit,
                    &ExecExit {
                        code,
                        signal,
                        wall_time_ms,
                    },
                )
                .await?;
                return Ok(true);
            }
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
