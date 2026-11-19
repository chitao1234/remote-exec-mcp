use remote_exec_proto::rpc::{
    ExecControlResponse, ExecStartRequest, ExecWriteRequest, RpcErrorCode,
};
use remote_exec_test_support::wire_fixture::write_json;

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
    MalformedMissingInstanceId,
}

#[derive(Debug, Clone, Copy)]
pub enum ExecStartBehavior {
    Success,
    #[allow(dead_code, reason = "Shared across broker integration test crates")]
    RunningMissingDaemonSessionId,
    ReplayGap,
    CaptureFailure,
    CaptureFailureFirst,
    ZeroOutput,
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
        | ExecStartBehavior::CaptureFailureFirst
        | ExecStartBehavior::ZeroOutput => serde_json::to_value(ExecControlResponse {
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
    if req.chars.is_empty() && req.pty_size.is_none() {
        return Ok(serde_json::to_value(ExecControlResponse {
            daemon_session_id: req.daemon_session_id,
            daemon_instance_id: state.daemon_instance_id.lock().await.clone(),
            warnings: Vec::new(),
        })
        .unwrap());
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
        ExecWriteBehavior::MalformedMissingInstanceId => {}
    }
    drop(behavior);
    let daemon_instance_id = state.daemon_instance_id.lock().await.clone();

    let body = match response_behavior {
        ExecWriteBehavior::MalformedMissingInstanceId => {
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

pub(super) async fn serve(
    stream: &mut remote_exec_mux::MuxStream,
    state: StubDaemonState,
    kind: remote_exec_proto::generated::contract::MessageKind,
    body: &[u8],
) -> anyhow::Result<()> {
    use remote_exec_mux::read_frame;
    use remote_exec_proto::generated::contract::MessageKind;
    use remote_exec_proto::wire_contract::*;
    match kind {
        MessageKind::ExecOpen => {
            match remote_exec_test_support::wire_fixture::decode::<ExecOpen>(body)? {
                ExecOpen::Start(request) => {
                    let response = exec_start(state.clone(), request).await;
                    let id = state.daemon_session_id.lock().await.clone();
                    let delay = *state.exec_start_delay.lock().await;
                    let mut byte = [0; 1];
                    let sent = tokio::select! {_=tokio::time::sleep(delay)=>write_json(stream,MessageKind::ExecOpened,&response).await.is_ok(),_=tokio::io::AsyncReadExt::read(stream,&mut byte)=>false};
                    let takeover = if sent {
                        read_frame(stream).await.ok()
                    } else {
                        None
                    };
                    if !takeover.is_some_and(|(kind, _)| kind == MessageKind::ExecTakeover) {
                        state
                            .exec_active
                            .store(false, std::sync::atomic::Ordering::Release);
                        state.exec_finished.send_replace(true);
                        return Ok(());
                    }
                    state
                        .exec_initial_ack_calls
                        .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
                    output(
                        stream,
                        state,
                        &ExecResume {
                            daemon_session_id: id,
                            from_offset: 0,
                        },
                    )
                    .await
                }
                ExecOpen::Resume(resume) => {
                    if resume.daemon_session_id != *state.daemon_session_id.lock().await
                        || !state.exec_active.load(std::sync::atomic::Ordering::Acquire)
                    {
                        remote_exec_mux::write_error(
                            stream,
                            &DomainError::new(
                                RpcErrorCode::UnknownSession,
                                "Unknown daemon session",
                            ),
                        )
                        .await?;
                        return Ok(());
                    }
                    write_json(
                        stream,
                        MessageKind::ExecOpened,
                        &ExecControlResponse {
                            daemon_session_id: resume.daemon_session_id.clone(),
                            daemon_instance_id: state.daemon_instance_id.lock().await.clone(),
                            warnings: Vec::new(),
                        },
                    )
                    .await?;
                    output(stream, state, &resume).await
                }
            }
        }
        MessageKind::ExecStop => {
            state
                .exec_terminate_calls
                .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
            state.exec_finished.send_replace(true);
            write_json(stream, MessageKind::ExecStopped, &ExecStopped {}).await?;
            Ok(())
        }
        MessageKind::ExecRelease => {
            let release: ExecRelease = remote_exec_test_support::wire_fixture::decode(body)?;
            state
                .exec_release_calls
                .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
            if state
                .exec_release_unknown
                .swap(false, std::sync::atomic::Ordering::AcqRel)
            {
                remote_exec_mux::write_error(
                    stream,
                    &DomainError::new(
                        RpcErrorCode::UnknownSession,
                        "ownership index no longer has the source",
                    ),
                )
                .await?;
                return Ok(());
            }
            let mut blocked = state.exec_release_blocked.subscribe();
            let mut byte = [0; 1];
            while *blocked.borrow_and_update() {
                tokio::select! {changed=blocked.changed()=>changed?,_=tokio::io::AsyncReadExt::read(stream,&mut byte)=>return Ok(())}
            }

            if let ExecReleaseMode::Committed(offset) = release.mode {
                let expected = if matches!(
                    *state.exec_start_behavior.lock().await,
                    ExecStartBehavior::ReplayGap
                ) {
                    103
                } else if matches!(
                    *state.exec_start_behavior.lock().await,
                    ExecStartBehavior::ZeroOutput
                ) {
                    0
                } else {
                    16
                };
                anyhow::ensure!(
                    offset == expected,
                    "release must confirm exact terminal coordinate"
                );
            }
            state
                .exec_active
                .store(false, std::sync::atomic::Ordering::Release);
            write_json(stream, MessageKind::ExecReleased, &ExecReleased {}).await?;
            Ok(())
        }
        _ => unreachable!(),
    }
}
async fn output(
    stream: &mut remote_exec_mux::MuxStream,
    state: StubDaemonState,
    request: &remote_exec_proto::wire_contract::ExecResume,
) -> anyhow::Result<()> {
    use remote_exec_mux::read_frame;
    use remote_exec_proto::generated::contract::MessageKind;
    use remote_exec_proto::wire_contract::*;
    let delay = *state.exec_attach_delay.lock().await;
    tokio::time::sleep(delay).await;
    let mut blocked = state.exec_attach_blocked.subscribe();
    let mut byte = [0; 1];
    while *blocked.borrow_and_update() {
        tokio::select! {changed=blocked.changed()=>changed?,_=tokio::io::AsyncReadExt::read(stream,&mut byte)=>return Ok(())}
    }
    let behavior = *state.exec_start_behavior.lock().await;
    if matches!(behavior, ExecStartBehavior::ZeroOutput) {
        write_json(
            stream,
            MessageKind::ExecTerminal,
            &SourceTerminal {
                final_offset: 0,
                outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                wall_time_ms: 1,
            },
        )
        .await?;
        tokio::io::AsyncWriteExt::shutdown(stream).await?;
        return Ok(());
    }
    if matches!(
        behavior,
        ExecStartBehavior::CaptureFailure | ExecStartBehavior::CaptureFailureFirst
    ) {
        let end = if matches!(behavior, ExecStartBehavior::CaptureFailure) {
            write_json(
                stream,
                MessageKind::ReplayInfo,
                &ReplayInfo {
                    earliest_offset: 0,
                    total_bytes: 4,
                },
            )
            .await?;
            write_json(
                stream,
                MessageKind::ExecOutputChunk,
                &ExecOutputChunk {
                    from_offset: 0,
                    text: "kept".into(),
                },
            )
            .await?;
            4
        } else {
            0
        };
        let error = remote_exec_mux::domain_to_wire(
            &DomainError::new(RpcErrorCode::FileWriteFailed, "replay capture failed")
                .with_operation("exec_capture"),
        );
        write_json(
            stream,
            MessageKind::ExecTerminal,
            &SourceTerminal {
                final_offset: end,
                outcome: SourceOutcome::CaptureFailed(CaptureFailure {
                    error,
                    process_exit: None,
                }),
                wall_time_ms: 1,
            },
        )
        .await?;
    } else if matches!(behavior, ExecStartBehavior::ReplayGap) {
        write_json(
            stream,
            MessageKind::ReplayInfo,
            &ReplayInfo {
                earliest_offset: 100,
                total_bytes: 103,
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
                    from_offset: request.from_offset.max(100),
                    text: "END"[(request.from_offset.max(100) - 100) as usize..].into(),
                },
            )
            .await?;
        }
        write_json(
            stream,
            MessageKind::ExecTerminal,
            &SourceTerminal {
                final_offset: 103,
                outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                wall_time_ms: 1,
            },
        )
        .await?;
    } else {
        state
            .exec_attach_calls
            .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
        let mut finished = state.exec_finished.subscribe();
        let initial = *finished.borrow_and_update();
        write_json(
            stream,
            MessageKind::ReplayInfo,
            &ReplayInfo {
                earliest_offset: 0,
                total_bytes: if initial { 16 } else { 5 },
            },
        )
        .await?;
        let mut offset = request.from_offset;
        for (index, (start, text)) in [(0, "ready"), (5, "poll output")].into_iter().enumerate() {
            if index == 1 && !initial {
                while !*finished.borrow_and_update() {
                    tokio::select! {changed=finished.changed()=>changed?,frame=read_frame(stream)=>{frame?;}}
                }
            }
            let end = start + text.len() as u64;
            if offset < end {
                let skip = offset.saturating_sub(start) as usize;
                write_json(
                    stream,
                    MessageKind::ExecOutputChunk,
                    &ExecOutputChunk {
                        from_offset: start + skip as u64,
                        text: text[skip..].into(),
                    },
                )
                .await?;
                offset = end;
            }
        }
        write_json(
            stream,
            MessageKind::ExecTerminal,
            &SourceTerminal {
                final_offset: 16,
                outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                wall_time_ms: 500,
            },
        )
        .await?;
    }
    tokio::io::AsyncWriteExt::shutdown(stream).await?;
    Ok(())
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
    use remote_exec_mux::{read_frame, write_frame};
    use remote_exec_proto::generated::contract::MessageKind;
    use remote_exec_proto::wire_contract::*;
    let open: TranscriptOpen = remote_exec_test_support::wire_fixture::decode(body)?;
    let store = state
        .transcripts
        .get_or_try_init(|| {
            TranscriptStore::open(TranscriptConfig {
                dir: state.transcript_dir.path().to_path_buf(),
                ..TranscriptConfig::default()
            })
        })
        .await?;
    let opened = match open.mode {
        TranscriptOpenMode::CreateNew => store.create_session(&open.public_session_id).await,
        TranscriptOpenMode::Resume => store.open_session(&open.public_session_id).await,
        TranscriptOpenMode::Continue => {
            store
                .continue_session(&open.public_session_id, open.from_offset)
                .await
        }
    };
    let opened = match opened {
        Ok(opened) => opened,
        Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => {
            remote_exec_mux::write_error(
                stream,
                &DomainError::new(
                    RpcErrorCode::TranscriptExists,
                    "transcript session already exists",
                ),
            )
            .await?;
            return Ok(());
        }
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
            remote_exec_mux::write_error(
                stream,
                &DomainError::new(
                    RpcErrorCode::TranscriptNotFound,
                    "transcript session does not exist",
                ),
            )
            .await?;
            return Ok(());
        }
        Err(error) => return Err(error.into()),
    };
    state
        .transcript_open_calls
        .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
    wait_transcript_response(stream, &state, MessageKind::TranscriptOpen).await?;
    write_json(stream, MessageKind::TranscriptOpenResult, &opened).await?;
    loop {
        let (kind, body) = read_frame(stream).await?;
        match kind {
            MessageKind::TranscriptAppendHeader => {
                let header: TranscriptAppendHeader =
                    remote_exec_test_support::wire_fixture::decode(&body)?;
                let (kind, bytes) = read_frame(stream).await?;
                anyhow::ensure!(
                    kind == MessageKind::RawData && bytes.len() as u64 == header.length,
                    "invalid transcript append"
                );
                if *state.transcript_rejected.borrow() == Some(MessageKind::TranscriptAppendHeader)
                {
                    remote_exec_mux::write_error(
                        stream,
                        &DomainError::new(
                            RpcErrorCode::FileWriteFailed,
                            "transcript archive append storage failed",
                        ),
                    )
                    .await?;
                    return Ok(());
                }
                store
                    .append(&open.public_session_id, header.from_offset, &bytes)
                    .await?;
                state
                    .transcript_append_calls
                    .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
                wait_transcript_response(stream, &state, MessageKind::TranscriptAppendHeader)
                    .await?;
                let (earliest_offset, through_offset) =
                    store.offsets(&open.public_session_id).await?;
                write_json(
                    stream,
                    MessageKind::TranscriptAck,
                    &TranscriptAck {
                        earliest_offset,
                        through_offset,
                    },
                )
                .await?;
            }
            MessageKind::ExecGap => {
                let gap: GapInfo = remote_exec_test_support::wire_fixture::decode(&body)?;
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
                let (earliest_offset, through_offset) =
                    store.offsets(&open.public_session_id).await?;
                write_json(
                    stream,
                    MessageKind::TranscriptAck,
                    &TranscriptAck {
                        earliest_offset,
                        through_offset,
                    },
                )
                .await?;
            }
            MessageKind::TranscriptRead => {
                let request: TranscriptRead =
                    remote_exec_test_support::wire_fixture::decode(&body)?;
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
                        earliest_offset: chunk.earliest_offset,
                        from_offset: from,
                        file_offset: chunk.file_offset,
                        length: bytes.len() as u64,
                        total_bytes: total,
                    },
                )
                .await?;
                write_frame(stream, MessageKind::RawData, &bytes).await?;
            }
            MessageKind::TranscriptSeal => {
                let seal: TranscriptSeal = remote_exec_test_support::wire_fixture::decode(&body)?;
                if *state.transcript_rejected.borrow() == Some(MessageKind::TranscriptSeal) {
                    remote_exec_mux::write_error(
                        stream,
                        &DomainError::new(
                            RpcErrorCode::FileWriteFailed,
                            "transcript archive seal storage failed",
                        ),
                    )
                    .await?;
                    return Ok(());
                }
                let sealed = store.seal(&open.public_session_id, &seal).await?;
                write_json(
                    stream,
                    MessageKind::TranscriptSealed,
                    &TranscriptSealed {
                        earliest_offset: sealed.earliest_offset,
                    },
                )
                .await?;
            }

            other => anyhow::bail!("unexpected transcript request {other:?}"),
        }
    }
}
