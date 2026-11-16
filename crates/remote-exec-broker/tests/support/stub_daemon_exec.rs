use remote_exec_proto::rpc::{
    ExecControlResponse, ExecStartRequest, ExecWriteRequest, RpcErrorCode,
};

use super::StubDaemonState;
use remote_exec_proto::error::Error as DomainError;

#[derive(Debug, Clone, Copy)]
pub enum ExecWriteBehavior {
    Success,
    #[allow(dead_code, reason = "Shared across broker integration test crates")]
    TemporaryFailureOnce,
    #[allow(dead_code, reason = "Shared across broker integration test crates")]
    UnknownSession,
    #[allow(dead_code, reason = "Shared across broker integration test crates")]
    MalformedCompletedMissingExitCode,
}

#[derive(Debug, Clone, Copy)]
pub enum ExecStartBehavior {
    Success,
    #[allow(dead_code, reason = "Shared across broker integration test crates")]
    RunningMissingDaemonSessionId,
    ReplayGap,
    CaptureFailure,
    CaptureFailureFirst,
}

pub(crate) async fn set_exec_start_behavior(state: &StubDaemonState, behavior: ExecStartBehavior) {
    *state.exec_start_behavior.lock().await = behavior;
}

pub(crate) async fn set_exec_write_behavior(state: &StubDaemonState, behavior: ExecWriteBehavior) {
    *state.exec_write_behavior.lock().await = behavior;
}

// Values are intentional here: malformed control payloads exercise decoding.
pub(super) async fn exec_start(
    state: StubDaemonState,
    _req: ExecStartRequest,
) -> serde_json::Value {
    let mut calls = state.exec_start_calls.lock().await;
    *calls += 1;
    if *calls > 1 {
        *state.daemon_session_id.lock().await = remote_exec_host::ids::new_exec_session_id();
    }
    drop(calls);
    state
        .exec_active
        .store(true, std::sync::atomic::Ordering::Release);
    let behavior = *state.exec_start_behavior.lock().await;
    let warnings = state.exec_start_warnings.lock().await.clone();
    let daemon_instance_id = state.daemon_instance_id.lock().await.clone();
    let daemon_session_id = state.daemon_session_id.lock().await.clone();

    state.exec_finished.send_replace(false);
    match behavior {
        ExecStartBehavior::Success
        | ExecStartBehavior::ReplayGap
        | ExecStartBehavior::CaptureFailure
        | ExecStartBehavior::CaptureFailureFirst => serde_json::to_value(ExecControlResponse {
            daemon_session_id,
            daemon_instance_id,
            warnings,
        })
        .unwrap(),
        ExecStartBehavior::RunningMissingDaemonSessionId => {
            serde_json::json!({ "daemon_session_id": "", "daemon_instance_id": daemon_instance_id, "warnings": warnings })
        }
    }
}

// Keep malformed payload injection separate from ordinary typed RPC helpers.
pub(super) async fn exec_write(
    state: StubDaemonState,
    req: ExecWriteRequest,
) -> Result<serde_json::Value, DomainError> {
    let expected_daemon_session_id = state.daemon_session_id.lock().await.clone();
    if req.daemon_session_id != expected_daemon_session_id {
        return Err(DomainError::new(
            RpcErrorCode::UnknownSession,
            "Unknown daemon session",
        ));
    }

    *state.last_exec_write_request.lock().await = Some(req.clone());
    let mut behavior = state.exec_write_behavior.lock().await;
    let response_behavior = *behavior;
    match *behavior {
        ExecWriteBehavior::Success => {}
        ExecWriteBehavior::TemporaryFailureOnce => {
            *behavior = ExecWriteBehavior::Success;
            return Err(DomainError::new(
                RpcErrorCode::RequestTimeout,
                "temporary failure",
            ));
        }
        ExecWriteBehavior::UnknownSession => {
            return Err(DomainError::new(
                RpcErrorCode::UnknownSession,
                "Unknown daemon session",
            ));
        }
        ExecWriteBehavior::MalformedCompletedMissingExitCode => {}
    }
    drop(behavior);
    let daemon_instance_id = state.daemon_instance_id.lock().await.clone();

    let body = match response_behavior {
        ExecWriteBehavior::MalformedCompletedMissingExitCode => {
            serde_json::json!({"daemon_session_id": req.daemon_session_id, "warnings": []})
        }
        _ => {
            state.exec_finished.send_replace(true);
            serde_json::to_value(ExecControlResponse {
                daemon_session_id: req.daemon_session_id,
                daemon_instance_id,
                warnings: Vec::new(),
            })
            .unwrap()
        }
    };

    Ok(body)
}

pub(super) async fn attach(
    stream: &mut remote_exec_mux::MuxStream,
    state: StubDaemonState,
    body: &[u8],
) -> anyhow::Result<()> {
    use remote_exec_proto::generated::contract::MessageKind;
    use remote_exec_proto::wire_contract::{
        ExecAck, ExecAttach, ExecExit, ExecOutputChunk, OutputStream, ReplayInfo,
    };
    let delay = *state.exec_attach_delay.lock().await;
    tokio::time::sleep(delay).await;
    let mut blocked = state.exec_attach_blocked.subscribe();
    let mut byte = [0u8; 1];
    while *blocked.borrow_and_update() {
        tokio::select! {
            changed = blocked.changed() => { changed?; }
            _ = tokio::io::AsyncReadExt::read(stream, &mut byte) => return Ok(()),
        }
    }
    let request: ExecAttach = serde_json::from_slice(body)?;
    if request.daemon_session_id != *state.daemon_session_id.lock().await
        || !state.exec_active.load(std::sync::atomic::Ordering::Acquire)
    {
        remote_exec_mux::write_error(
            stream,
            &remote_exec_proto::error::Error::new(
                RpcErrorCode::UnknownSession,
                "Unknown daemon session",
            ),
        )
        .await?;
        return Ok(());
    }
    if matches!(
        *state.exec_start_behavior.lock().await,
        ExecStartBehavior::CaptureFailure | ExecStartBehavior::CaptureFailureFirst
    ) {
        if matches!(
            *state.exec_start_behavior.lock().await,
            ExecStartBehavior::CaptureFailure
        ) {
            remote_exec_mux::write_json(
                stream,
                MessageKind::ReplayInfo,
                &ReplayInfo {
                    earliest_offset: 0,
                    total_bytes: 4,
                    gaps: Vec::new(),
                },
            )
            .await?;
            remote_exec_mux::write_json(
                stream,
                MessageKind::ExecOutputChunk,
                &ExecOutputChunk {
                    seq: 0,
                    stream: OutputStream::Stdout,
                    text: "kept".to_owned(),
                },
            )
            .await?;
        }
        remote_exec_mux::write_error(
            stream,
            &DomainError::new(RpcErrorCode::FileWriteFailed, "replay capture failed")
                .with_operation("exec_capture"),
        )
        .await?;
        state
            .exec_active
            .store(false, std::sync::atomic::Ordering::Release);
        return Ok(());
    }
    if matches!(
        *state.exec_start_behavior.lock().await,
        ExecStartBehavior::ReplayGap
    ) {
        write_json_gap_replay(stream, &request, &state).await?;
        return Ok(());
    }
    let mut finished = state.exec_finished.subscribe();
    state
        .exec_attach_calls
        .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
    let initial = *finished.borrow_and_update();
    remote_exec_mux::write_json(
        stream,
        MessageKind::ReplayInfo,
        &ReplayInfo {
            gaps: Vec::new(),
            earliest_offset: 0,
            total_bytes: if initial { 16 } else { 5 },
        },
    )
    .await?;
    let mut offset = request.from_offset;
    let chunks = [(0, "ready"), (5, "poll output")];
    for (index, (start, text)) in chunks.into_iter().enumerate() {
        if index == 1 && !initial {
            while !*finished.borrow_and_update() {
                tokio::select! {
                    changed = finished.changed() => { changed?; }
                    frame = remote_exec_mux::read_frame(stream) => { frame?; }
                }
            }
        }
        let end = start + text.len() as u64;
        if offset < end {
            let skip = offset.saturating_sub(start) as usize;
            remote_exec_mux::write_json(
                stream,
                MessageKind::ExecOutputChunk,
                &ExecOutputChunk {
                    seq: start + skip as u64,
                    stream: OutputStream::Stdout,
                    text: text[skip..].to_string(),
                },
            )
            .await?;
            offset = end;
        }
    }
    remote_exec_mux::write_json(
        stream,
        MessageKind::ExecExit,
        &ExecExit {
            code: 0,
            signal: None,
            wall_time_ms: 500,
        },
    )
    .await?;
    loop {
        let (kind, body) = remote_exec_mux::read_frame(stream).await?;
        if kind == MessageKind::ExecAck && serde_json::from_slice::<ExecAck>(&body)?.terminal {
            let ack: ExecAck = serde_json::from_slice(&body)?;
            if request.daemon_session_id == *state.daemon_session_id.lock().await {
                state
                    .exec_active
                    .store(false, std::sync::atomic::Ordering::Release);
            }
            remote_exec_mux::write_json(stream, MessageKind::ExecAck, &ack).await?;
            return Ok(());
        }
    }
}

async fn wait_transcript_response(
    stream: &mut remote_exec_mux::MuxStream,
    state: &StubDaemonState,
    kind: remote_exec_proto::generated::contract::MessageKind,
) -> anyhow::Result<()> {
    let mut blocked = state.transcript_blocked.subscribe();
    let mut byte = [0u8; 1];
    while *blocked.borrow_and_update() == Some(kind) {
        tokio::select! {
            changed = blocked.changed() => { changed?; }
            _ = tokio::io::AsyncReadExt::read(stream, &mut byte) => anyhow::bail!("transcript request cancelled"),
        }
    }
    Ok(())
}

pub(super) async fn transcript(
    stream: &mut remote_exec_mux::MuxStream,
    state: StubDaemonState,
    body: &[u8],
) -> anyhow::Result<()> {
    use remote_exec_host::exec::transcript_store::{TranscriptConfig, TranscriptStore};
    use remote_exec_mux::{read_frame, write_frame, write_json};
    use remote_exec_proto::generated::contract::MessageKind;
    use remote_exec_proto::wire_contract::*;
    let open: TranscriptOpen = serde_json::from_slice(body)?;
    let store = state
        .transcripts
        .get_or_try_init(|| {
            TranscriptStore::open(TranscriptConfig {
                dir: state.transcript_dir.path().to_path_buf(),
                ..TranscriptConfig::default()
            })
        })
        .await?;
    let opened = store
        .open_session(&open.public_session_id, "running")
        .await?;
    state
        .transcript_open_calls
        .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
    wait_transcript_response(stream, &state, MessageKind::TranscriptOpen).await?;
    write_json(stream, MessageKind::TranscriptOpenResult, &opened).await?;
    loop {
        let (kind, body) = read_frame(stream).await?;
        match kind {
            MessageKind::TranscriptAppendHeader => {
                let header: TranscriptAppendHeader = serde_json::from_slice(&body)?;
                let (kind, bytes) = read_frame(stream).await?;
                anyhow::ensure!(
                    kind == MessageKind::RawData && bytes.len() as u64 == header.length,
                    "invalid transcript append"
                );
                store
                    .append(&open.public_session_id, header.from_offset, &bytes)
                    .await?;
                state
                    .transcript_append_calls
                    .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
                wait_transcript_response(stream, &state, MessageKind::TranscriptAppendHeader)
                    .await?;
                write_json(
                    stream,
                    MessageKind::TranscriptAck,
                    &TranscriptAck {
                        through_offset: store.offsets(&open.public_session_id).await?.1,
                    },
                )
                .await?;
            }
            MessageKind::ExecGap => {
                let gap: GapInfo = serde_json::from_slice(&body)?;
                let reason = match gap.reason {
                    GapReason::ReplayOverflow => remote_exec_host::exec::transcript_store::TranscriptGapReason::ReplayOverflow,
                    GapReason::SinkOutage => remote_exec_host::exec::transcript_store::TranscriptGapReason::SinkOutage,
                    GapReason::TranscriptTrim => remote_exec_host::exec::transcript_store::TranscriptGapReason::TranscriptTrim,
                };
                store
                    .record_gap(
                        &open.public_session_id,
                        gap.from_offset,
                        gap.to_offset,
                        reason,
                    )
                    .await?;
                write_json(
                    stream,
                    MessageKind::TranscriptAck,
                    &TranscriptAck {
                        through_offset: store.offsets(&open.public_session_id).await?.1,
                    },
                )
                .await?;
            }
            MessageKind::TranscriptRead => {
                let request: TranscriptRead = serde_json::from_slice(&body)?;
                state
                    .transcript_read_calls
                    .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
                wait_transcript_response(stream, &state, MessageKind::TranscriptRead).await?;
                let chunk = store
                    .read_chunk(
                        &open.public_session_id,
                        request.from_offset,
                        request.max_bytes as usize,
                    )
                    .await?;
                let from = chunk.from_offset;
                let total = chunk.total_bytes;
                let bytes = chunk.bytes;
                write_json(
                    stream,
                    MessageKind::TranscriptReadResult,
                    &TranscriptReadResult {
                        from_offset: from,
                        file_offset: chunk.file_offset,
                        length: bytes.len() as u64,
                        total_bytes: total,
                    },
                )
                .await?;
                write_frame(stream, MessageKind::RawData, &bytes).await?;
            }
            MessageKind::TranscriptClose => {
                store.close(&open.public_session_id, "exited").await?;
                return Ok(());
            }
            other => anyhow::bail!("unexpected transcript request {other:?}"),
        }
    }
}

async fn write_json_gap_replay(
    stream: &mut remote_exec_mux::MuxStream,
    request: &remote_exec_proto::wire_contract::ExecAttach,
    state: &StubDaemonState,
) -> anyhow::Result<()> {
    use remote_exec_mux::{read_frame, write_json};
    use remote_exec_proto::generated::contract::MessageKind;
    use remote_exec_proto::wire_contract::*;
    write_json(
        stream,
        MessageKind::ReplayInfo,
        &ReplayInfo {
            earliest_offset: 100,
            total_bytes: 103,
            gaps: Vec::new(),
        },
    )
    .await?;
    if request.from_offset < 100 {
        write_json(
            stream,
            MessageKind::ExecGap,
            &GapInfo {
                from_offset: request.from_offset,
                to_offset: 100,
                reason: GapReason::ReplayOverflow,
            },
        )
        .await?;
    }
    if request.from_offset < 103 {
        write_json(
            stream,
            MessageKind::ExecOutputChunk,
            &ExecOutputChunk {
                seq: 0,
                stream: OutputStream::Stdout,
                text: "END"[(request.from_offset.max(100) - 100) as usize..].to_owned(),
            },
        )
        .await?;
    }
    write_json(
        stream,
        MessageKind::ExecExit,
        &ExecExit {
            code: 0,
            signal: None,
            wall_time_ms: 1,
        },
    )
    .await?;
    loop {
        let (kind, body) = read_frame(stream).await?;
        if kind == MessageKind::ExecAck {
            let ack: ExecAck = serde_json::from_slice(&body)?;
            if ack.terminal {
                anyhow::ensure!(
                    ack.through_offset == 103,
                    "terminal ACK must use the actual logical total"
                );
                state
                    .exec_active
                    .store(false, std::sync::atomic::Ordering::Release);
                write_json(stream, MessageKind::ExecAck, &ack).await?;
                return Ok(());
            }
        }
    }
}
