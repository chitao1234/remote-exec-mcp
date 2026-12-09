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
    GapInfo, TranscriptAck, TranscriptAppendHeader, TranscriptOpen, TranscriptOpenMode,
    TranscriptOpenResult, TranscriptReadResult, TranscriptSeal, TranscriptSealed,
};
use tokio_util::sync::CancellationToken;

use crate::AppState;

/// Serve one `TranscriptOpen` stream for the lifetime of a transcript.
#[tracing::instrument(skip_all, fields(broker_id = %broker_id, session_id = %open.public_session_id))]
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
    if !check_active(&ownership, &broker_id, &cancel, &mut guard, &mut stream).await {
        return;
    }
    let initialized = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = ownership.owner_expired() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = state.transcript_store() => result,
    };
    let store = match initialized.and_then(|store| store.for_broker(&broker_id)) {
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
    if !check_active(&ownership, &broker_id, &cancel, &mut guard, &mut stream).await {
        return;
    }
    let opened = match tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = ownership.owner_expired() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = async { match open.mode {
            TranscriptOpenMode::CreateNew => store.create_session(&session_id).await,
            TranscriptOpenMode::Resume => store.open_session(&session_id).await,
            TranscriptOpenMode::Continue => store.continue_session(&session_id, open.from_offset).await,
        } } => result,
    } {
        Ok(opened) => opened,
        Err(error) => {
            reject_store(&mut guard, &mut stream, "transcript_open", error).await;
            return;
        }
    };
    let result = TranscriptOpenResult {
        path: opened.path.display().to_string(),
        received_offset: opened.received_offset,
        total_bytes: opened.total_bytes,
        earliest_offset: opened.earliest_offset,
        seal: opened.seal,
        gaps: Some(
            opened
                .gaps
                .into_iter()
                .filter(|gap| gap.to_offset > open.gaps_from_offset)
                .map(|gap| GapInfo {
                    from_offset: gap.from_offset,
                    to_offset: gap.to_offset,
                    reason: match gap.reason {
                        remote_exec_host::exec::transcript_store::TranscriptGapReason::TranscriptTrim => {
                            remote_exec_proto::wire_contract::GapReason::TranscriptTrim
                        }
                        remote_exec_host::exec::transcript_store::TranscriptGapReason::ReplayOverflow => {
                            remote_exec_proto::wire_contract::GapReason::ReplayOverflow
                        }
                        remote_exec_host::exec::transcript_store::TranscriptGapReason::SinkOutage => {
                            remote_exec_proto::wire_contract::GapReason::SinkOutage
                        }
                    },
                })
                .collect(),
        ),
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
            _ = ownership.owner_expired() => break,
            frame = read_frame(&mut stream) => frame,
        };
        let Ok((kind, body)) = frame else {
            break;
        };
        if !check_active(&ownership, &broker_id, &cancel, &mut guard, &mut stream).await {
            break;
        }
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
                    _ = ownership.owner_expired() => break,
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
                if !check_active(&ownership, &broker_id, &cancel, &mut guard, &mut stream).await {
                    break;
                }
                let appended = match store
                    .append(&session_id, header.from_offset, &payload)
                    .await
                {
                    Ok(appended) => appended,
                    Err(error) => {
                        reject_store(&mut guard, &mut stream, "transcript_append", error).await;
                        break;
                    }
                };
                if write_message::<msg::TranscriptAck>(
                    &mut stream,
                    &TranscriptAck {
                        through_offset: appended.through_offset,
                        earliest_offset: appended.earliest_offset,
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
                let opened = match store
                    .record_gap(&session_id, gap.from_offset, gap.to_offset, reason)
                    .await
                {
                    Ok(opened) => opened,
                    Err(error) => {
                        reject_store(&mut guard, &mut stream, "transcript_gap", error).await;
                        break;
                    }
                };
                if !check_active(&ownership, &broker_id, &cancel, &mut guard, &mut stream).await {
                    break;
                }
                if write_message::<msg::TranscriptAck>(
                    &mut stream,
                    &TranscriptAck {
                        through_offset: opened.received_offset,
                        earliest_offset: opened.earliest_offset,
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
                        reject_store(&mut guard, &mut stream, "transcript_read", error).await;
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
                        earliest_offset: chunk.earliest_offset,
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
                    Ok(opened) => {
                        if write_message::<msg::TranscriptSealed>(
                            &mut stream,
                            &TranscriptSealed {
                                earliest_offset: opened.earliest_offset,
                            },
                        )
                        .await
                        .is_ok()
                        {
                            super::reply::finish(&mut guard, &mut stream).await;
                        }
                    }
                    Err(error) => {
                        reject_store(&mut guard, &mut stream, "transcript_seal", error).await;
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

fn store_error_code(error: &std::io::Error) -> RpcErrorCode {
    match error.kind() {
        std::io::ErrorKind::NotFound => RpcErrorCode::TranscriptNotFound,
        std::io::ErrorKind::AlreadyExists => RpcErrorCode::TranscriptExists,
        std::io::ErrorKind::InvalidInput => RpcErrorCode::BadRequest,
        _ => RpcErrorCode::Internal,
    }
}

async fn reject_store(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    operation: &'static str,
    cause: std::io::Error,
) {
    let error = remote_exec_proto::system_error::with_io(
        DomainError::new(store_error_code(&cause), cause.to_string()).with_operation(operation),
        None,
        &cause,
    );
    let _ = super::reply::send_error(guard, stream, &error).await;
}

async fn check_active(
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
    cancel: &CancellationToken,
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
) -> bool {
    if cancel.is_cancelled() || stream.get_ref().get_ref().is_closed() {
        return false;
    }
    if let Err(error) = ownership.owner_token(broker_id) {
        let _ = super::reply::send_error(guard, stream, &error).await;
        return false;
    }
    true
}

async fn reject(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    code: RpcErrorCode,
    message: &str,
) {
    let error = DomainError::new(code, message).with_operation("transcript");
    let _ = super::reply::send_error(guard, stream, &error).await;
}

async fn reject_invalid(guard: &mut StreamAbortGuard, stream: &mut MuxStream, message: &str) {
    reject(guard, stream, RpcErrorCode::BadRequest, message).await;
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ownership::{BrokerOwner, Ownership};

    #[tokio::test]
    async fn expired_owner_waiting_for_payload_cannot_modify_a_resumed_archive() {
        let directory = tempfile::tempdir().unwrap();
        let config: crate::config::DaemonConfig = serde_json::from_value(serde_json::json!({
            "target": "transcript-owner",
            "daemon_id": "transcript-owner",
            "default_workdir": directory.path(),
            "exec_replay": { "dir": directory.path().join("replay") },
            "exec_output": { "dir": directory.path().join("output") },
        }))
        .unwrap();
        let state = Arc::new(remote_exec_host::build_runtime_state((&config).into()).unwrap());
        state.set_transcript_config(config.exec_output);
        let ownership = Ownership::default();
        let owner = BrokerOwner::new("00000000-0000-4000-8000-000000000001");
        let stale = ownership.bind(owner.clone());
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, _, _) = remote_exec_mux::start_client(Box::new(client_io), Default::default());
        let (server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server_io), Default::default());
        let mut request = client.open_stream().await.unwrap();
        write_message::<msg::TranscriptOpen>(
            &mut request,
            &TranscriptOpen {
                public_session_id: "same-session".into(),
                mode: TranscriptOpenMode::CreateNew,
                from_offset: 0,
                gaps_from_offset: 0,
            },
        )
        .await
        .unwrap();
        let mut stream = inbound.recv().await.unwrap();
        let (_, body) = read_frame(&mut stream).await.unwrap();
        let open = message_codec::decode::<msg::TranscriptOpen>(&body, 0).unwrap();
        let task = tokio::spawn(serve(
            stream,
            open,
            state.clone(),
            CancellationToken::new(),
            stale,
            "00000000-0000-4000-8000-000000000001".into(),
        ));
        assert_eq!(
            read_frame(&mut request).await.unwrap().0,
            MessageKind::TranscriptOpenResult
        );
        write_message::<msg::TranscriptAppendHeader>(
            &mut request,
            &TranscriptAppendHeader {
                from_offset: 0,
                length: 3,
            },
        )
        .await
        .unwrap();
        ownership.expire(&owner);
        tokio::time::timeout(std::time::Duration::from_secs(1), task)
            .await
            .unwrap()
            .unwrap();
        let restored = ownership.bind(BrokerOwner::new("00000000-0000-4000-8000-000000000001"));
        assert!(
            restored
                .owner_token("00000000-0000-4000-8000-000000000001")
                .is_ok()
        );
        let store = state
            .transcript_store()
            .await
            .unwrap()
            .for_broker("00000000-0000-4000-8000-000000000001")
            .unwrap();
        assert_eq!(store.offsets("same-session").await.unwrap(), (0, 0));
        store.append("same-session", 0, b"fresh").await.unwrap();
        let result = remote_exec_mux::write_frame(&mut request, MessageKind::RawData, b"old").await;
        if result.is_ok() {
            assert!(read_frame(&mut request).await.is_err());
        }
        assert_eq!(
            store.read_chunk("same-session", 0, 32).await.unwrap().bytes,
            b"fresh"
        );
        client.close();
        server.close();
        client.wait_closed().await;
        server.wait_closed().await;
    }
}
