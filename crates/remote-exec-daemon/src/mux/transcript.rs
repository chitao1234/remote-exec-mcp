//! Daemon-side transcript sink.
//!
//! The broker relays pushed exec output here when the local endpoint is this
//! daemon. Appends are offset-addressed and acknowledged after their actual
//! writes and ordinary flush complete.

use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;
use std::sync::Arc;

use remote_exec_mux::{MuxStream, StreamAbortGuard, read_frame, write_message};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    TranscriptAck, TranscriptAppendHeader, TranscriptOpen, TranscriptOpenResult,
    TranscriptReadResult, TranscriptSeal, TranscriptSealed,
};
use tokio_util::sync::CancellationToken;

use crate::AppState;

/// Serve one `TranscriptOpen` stream for the lifetime of a transcript.
pub(crate) async fn serve(
    mut stream: MuxStream,
    open: TranscriptOpen,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
) {
    let minor = stream.protocol_minor();
    let mut guard = stream.abort_guard();
    let session_id = open.public_session_id;
    let initialized = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = state.transcript_store() => result,
    };
    let store = match initialized {
        Ok(store) => store,
        Err(error) => {
            reject(
                &mut guard,
                &mut stream,
                RpcErrorCode::Internal,
                &format!("exec transcript store is unavailable: {error}"),
            )
            .await;
            return;
        }
    };
    if cancel.is_cancelled() || stream.get_ref().get_ref().is_closed() {
        return;
    }
    if let Err(error) = ownership.claim_transcript(&broker_id, &session_id) {
        reject(
            &mut guard,
            &mut stream,
            RpcErrorCode::Unauthorized,
            &error.message,
        )
        .await;
        return;
    }
    let opened = match tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = store.open_session(&session_id) => result,
    } {
        Ok(opened) => opened,
        Err(error) => {
            reject(
                &mut guard,
                &mut stream,
                RpcErrorCode::Internal,
                &format!("failed to open transcript: {error}"),
            )
            .await;
            return;
        }
    };
    let result = TranscriptOpenResult {
        path: opened.path.display().to_string(),
        received_offset: opened.received_offset,
        total_bytes: opened.total_bytes,
        earliest_offset: opened.earliest_offset,
        seal: opened.seal,
    };
    if write_message::<msg::TranscriptOpenResult>(&mut stream, &result)
        .await
        .is_err()
    {
        return;
    }

    loop {
        let frame = tokio::select! {
            biased;
            _ = cancel.cancelled() => break,
            frame = read_frame(&mut stream) => frame,
        };
        let Ok((kind, body)) = frame else {
            break;
        };
        match kind {
            MessageKind::TranscriptAppendHeader => {
                let header: TranscriptAppendHeader =
                    match message_codec::decode::<msg::TranscriptAppendHeader>(&body, minor) {
                        Ok(header) => header,
                        Err(error) => {
                            reject_invalid(
                                &mut guard,
                                &mut stream,
                                &format!("invalid append header: {error}"),
                            )
                            .await;
                            break;
                        }
                    };
                let payload_frame = tokio::select! {
                    biased;
                    _ = cancel.cancelled() => break,
                    frame = read_frame(&mut stream) => frame,
                };
                let payload = match payload_frame {
                    Ok((MessageKind::RawData, payload)) => payload,
                    Ok((other, _)) => {
                        reject_invalid(
                            &mut guard,
                            &mut stream,
                            &format!("expected append payload, received {}", other.name()),
                        )
                        .await;
                        break;
                    }
                    Err(error) => {
                        tracing::debug!(%error, "transcript append payload read failed");
                        break;
                    }
                };
                if payload.len() as u64 != header.length {
                    reject_invalid(
                        &mut guard,
                        &mut stream,
                        &format!(
                            "append payload length {} does not match declared {}",
                            payload.len(),
                            header.length
                        ),
                    )
                    .await;
                    break;
                }
                let existing_total = match store.offsets(&session_id).await {
                    Ok((_, total)) => total,
                    Err(error) => {
                        reject(
                            &mut guard,
                            &mut stream,
                            RpcErrorCode::Internal,
                            &format!("failed to read transcript offsets: {error}"),
                        )
                        .await;
                        break;
                    }
                };
                let delta = header
                    .from_offset
                    .saturating_add(payload.len() as u64)
                    .saturating_sub(existing_total);
                let current = ownership.transcript_bytes_for_session(&session_id);
                let max = ownership.max_transcript_bytes_per_broker();
                if cancel.is_cancelled() || stream.get_ref().get_ref().is_closed() {
                    break;
                }
                if current.saturating_add(delta) > max {
                    let needed = current.saturating_add(delta) - max;
                    match store.rotate_for_quota(&session_id, needed).await {
                        Ok(freed) => {
                            ownership.subtract_transcript_bytes_for_session(&session_id, freed)
                        }
                        Err(error) => {
                            reject(
                                &mut guard,
                                &mut stream,
                                RpcErrorCode::Internal,
                                &format!("failed to rotate transcript output: {error}"),
                            )
                            .await;
                            break;
                        }
                    }
                }
                if let Err(error) = ownership.add_transcript_bytes(&broker_id, &session_id, delta) {
                    let _ = guard.reject_ref(&mut stream, &error).await;
                    break;
                }
                let appended = match store
                    .append(&session_id, header.from_offset, &payload)
                    .await
                {
                    Ok(appended) => appended,
                    Err(error) => {
                        ownership.subtract_transcript_bytes(&broker_id, &session_id, delta);
                        reject(
                            &mut guard,
                            &mut stream,
                            RpcErrorCode::Internal,
                            &format!("failed to append transcript output: {error}"),
                        )
                        .await;
                        break;
                    }
                };
                for rotation in appended.rotations {
                    if rotation.removed {
                        ownership.release_transcript(&rotation.session_id);
                    } else {
                        ownership.subtract_transcript_bytes_for_session(
                            &rotation.session_id,
                            rotation.freed_bytes,
                        );
                    }
                }
                if write_message::<msg::TranscriptAck>(
                    &mut stream,
                    &TranscriptAck {
                        through_offset: appended.through_offset,
                    },
                )
                .await
                .is_err()
                {
                    break;
                }
            }
            MessageKind::ExecGap => {
                let Ok(gap) = message_codec::decode::<msg::ExecGap>(&body, minor) else {
                    reject_invalid(&mut guard, &mut stream, "invalid transcript gap").await;
                    break;
                };
                use remote_exec_host::exec::transcript_store::TranscriptGapReason;
                let reason = match gap.reason {
                    remote_exec_proto::wire_contract::GapReason::ReplayOverflow => {
                        TranscriptGapReason::ReplayOverflow
                    }
                    remote_exec_proto::wire_contract::GapReason::SinkOutage => {
                        TranscriptGapReason::SinkOutage
                    }
                    remote_exec_proto::wire_contract::GapReason::TranscriptTrim => {
                        TranscriptGapReason::TranscriptTrim
                    }
                };
                if let Err(error) = store
                    .record_gap(&session_id, gap.from_offset, gap.to_offset, reason)
                    .await
                {
                    reject_invalid(
                        &mut guard,
                        &mut stream,
                        &format!("failed to save transcript gap: {error}"),
                    )
                    .await;
                    break;
                }
                let Ok((_, total)) = store.offsets(&session_id).await else {
                    break;
                };
                if write_message::<msg::TranscriptAck>(
                    &mut stream,
                    &TranscriptAck {
                        through_offset: total,
                    },
                )
                .await
                .is_err()
                {
                    break;
                }
            }
            MessageKind::TranscriptRead => {
                let Ok(read) = message_codec::decode::<msg::TranscriptRead>(&body, minor) else {
                    reject_invalid(&mut guard, &mut stream, "invalid transcript read").await;
                    break;
                };
                // One TranscriptRead returns one RawData envelope. Select its
                // sendable range before allocating/reading, not after the read.
                let max_bytes = read
                    .max_bytes
                    .min(MessageKind::RawData.max_envelope_bytes().saturating_sub(1))
                    as usize;
                let chunk = match store
                    .read_chunk(&session_id, read.from_offset, max_bytes)
                    .await
                {
                    Ok(chunk) => chunk,
                    Err(error) => {
                        reject(
                            &mut guard,
                            &mut stream,
                            RpcErrorCode::Internal,
                            &format!("failed to read transcript: {error}"),
                        )
                        .await;
                        break;
                    }
                };
                let from = chunk.from_offset;
                let file_offset = chunk.file_offset;
                let total = chunk.total_bytes;
                let bytes = chunk.bytes;
                let length = bytes.len() as u64;
                if write_message::<msg::TranscriptReadResult>(
                    &mut stream,
                    &TranscriptReadResult {
                        from_offset: from,
                        file_offset,
                        length,
                        total_bytes: total,
                    },
                )
                .await
                .is_err()
                {
                    break;
                }
                if remote_exec_mux::write_owned_frame(
                    &mut stream,
                    MessageKind::RawData,
                    remote_exec_proto::message_codec::MessageBody::new(bytes),
                )
                .await
                .is_err()
                {
                    break;
                }
            }
            MessageKind::TranscriptSeal => {
                let seal: TranscriptSeal =
                    match message_codec::decode::<msg::TranscriptSeal>(&body, minor) {
                        Ok(seal) => seal,
                        Err(error) => {
                            reject_invalid(
                                &mut guard,
                                &mut stream,
                                &format!("invalid transcript seal: {error}"),
                            )
                            .await;
                            break;
                        }
                    };
                match store.seal(&session_id, &seal).await {
                    Ok(()) => {
                        if write_message::<msg::TranscriptSealed>(&mut stream, &TranscriptSealed {})
                            .await
                            .is_ok()
                        {
                            let _ = guard.finish_ref(&mut stream).await;
                        }
                    }
                    Err(error) => {
                        reject_invalid(
                            &mut guard,
                            &mut stream,
                            &format!("failed to seal transcript: {error}"),
                        )
                        .await;
                    }
                }
                break;
            }
            _ => {
                reject_invalid(&mut guard, &mut stream, "unexpected transcript message").await;
                break;
            }
        }
    }
}

async fn reject(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    code: RpcErrorCode,
    message: &str,
) {
    let _ = guard
        .reject_ref(stream, &DomainError::new(code, message))
        .await;
}

async fn reject_invalid(guard: &mut StreamAbortGuard, stream: &mut MuxStream, message: &str) {
    reject(guard, stream, RpcErrorCode::BadRequest, message).await;
}
