use anyhow::Context;
use remote_exec_mux::write_message;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;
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

pub(super) async fn exec_start(
    state: StubDaemonState,
    _req: ExecStartRequest,
) -> ExecControlResponse {
    let mut calls = state.exec_start_calls.lock().await;
    *calls += 1;
    let profile_output_bytes = state
        .exec_profile_output_bytes
        .load(std::sync::atomic::Ordering::Acquire);
    if profile_output_bytes > 0 || *calls > 1 {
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

    if profile_output_bytes > 0 {
        state.exec_profile_sessions.lock().await.insert(
            daemon_session_id.clone(),
            tokio::sync::watch::channel(false).0,
        );
    }
    state.exec_finished.send_replace(false);
    ExecControlResponse {
        daemon_session_id: if matches!(behavior, ExecStartBehavior::RunningMissingDaemonSessionId) {
            String::new()
        } else {
            daemon_session_id
        },
        daemon_instance_id,
        warnings,
    }
}

pub(super) enum ExecWriteReply {
    Typed(ExecControlResponse),
    Malformed(Vec<u8>),
}

pub(super) async fn exec_write(
    state: StubDaemonState,
    req: ExecWriteRequest,
) -> Result<ExecWriteReply, DomainError> {
    let profile_output_bytes = state
        .exec_profile_output_bytes
        .load(std::sync::atomic::Ordering::Acquire);
    let profile_finished = if profile_output_bytes > 0 {
        state
            .exec_profile_sessions
            .lock()
            .await
            .get(&req.daemon_session_id)
            .cloned()
    } else {
        None
    };
    let known_session = if profile_output_bytes > 0 {
        profile_finished.is_some()
    } else {
        req.daemon_session_id == *state.daemon_session_id.lock().await
    };
    if !known_session {
        return Err(DomainError::new(
            RpcErrorCode::UnknownSession,
            "Unknown daemon session",
        ));
    }
    if req.chars.is_empty() && req.pty_size.is_none() {
        return Ok(ExecWriteReply::Typed(ExecControlResponse {
            daemon_session_id: req.daemon_session_id,
            daemon_instance_id: state.daemon_instance_id.lock().await.clone(),
            warnings: Vec::new(),
        }));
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

    if matches!(
        response_behavior,
        ExecWriteBehavior::MalformedMissingInstanceId
    ) {
        // Deliberately omit required field 2, daemon_instance_id.
        let mut writer = remote_exec_proto::id_tlv::Writer::new();
        writer.field(1, req.daemon_session_id.as_bytes()).unwrap();
        return Ok(ExecWriteReply::Malformed(writer.as_slice().to_vec()));
    }
    if let Some(finished) = profile_finished {
        finished.send_replace(true);
    } else {
        state.exec_finished.send_replace(true);
    }
    Ok(ExecWriteReply::Typed(ExecControlResponse {
        daemon_session_id: req.daemon_session_id,
        daemon_instance_id,
        warnings: Vec::new(),
    }))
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
            match message_codec::decode::<msg::ExecOpen>(body, stream.protocol_minor())? {
                ExecOpen::Start(request) => {
                    let response = exec_start(state.clone(), request).await;
                    let id = state.daemon_session_id.lock().await.clone();
                    let delay = *state.exec_start_delay.lock().await;
                    let mut byte = [0; 1];
                    let sent = tokio::select! {_=tokio::time::sleep(delay)=>write_message::<msg::ExecOpened>(stream,&response).await.is_ok(),_=tokio::io::AsyncReadExt::read(stream,&mut byte)=>false};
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
                    write_message::<msg::ExecOpened>(
                        stream,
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
            write_message::<msg::ExecStopped>(stream, &ExecStopped {}).await?;
            Ok(())
        }
        MessageKind::ExecInterruptRequest => {
            let interrupt =
                message_codec::decode::<msg::ExecInterruptRequest>(body, stream.protocol_minor())?;
            anyhow::ensure!(
                interrupt.daemon_session_id == *state.daemon_session_id.lock().await,
                "unknown stub exec session"
            );
            state
                .exec_terminate_calls
                .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
            state.exec_finished.send_replace(true);
            write_message::<msg::ExecInterruptResponse>(
                stream,
                &ExecControlResponse {
                    daemon_session_id: interrupt.daemon_session_id,
                    daemon_instance_id: state.daemon_instance_id.lock().await.clone(),
                    warnings: Vec::new(),
                },
            )
            .await?;
            Ok(())
        }
        MessageKind::ExecRelease => {
            let release: ExecRelease =
                message_codec::decode::<msg::ExecRelease>(body, stream.protocol_minor())?;
            state
                .exec_release_calls
                .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
            if state
                .exec_release_unavailable_once
                .swap(false, std::sync::atomic::Ordering::AcqRel)
            {
                remote_exec_mux::write_error(
                    stream,
                    &DomainError::new(
                        RpcErrorCode::DaemonUnavailable,
                        "source cleanup is temporarily unavailable",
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
                let profile_output_bytes = state
                    .exec_profile_output_bytes
                    .load(std::sync::atomic::Ordering::Acquire);
                let expected = if profile_output_bytes > 0 {
                    profile_output_bytes as u64
                } else if matches!(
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
            state
                .exec_profile_sessions
                .lock()
                .await
                .remove(&release.daemon_session_id);
            write_message::<msg::ExecReleased>(stream, &ExecReleased {}).await?;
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
        write_message::<msg::ExecTerminal>(
            stream,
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
            write_message::<msg::ReplayInfo>(
                stream,
                &ReplayInfo {
                    earliest_offset: 0,
                    total_bytes: 4,
                },
            )
            .await?;
            write_message::<msg::ExecOutputChunk>(
                stream,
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
        write_message::<msg::ExecTerminal>(
            stream,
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
        write_message::<msg::ReplayInfo>(
            stream,
            &ReplayInfo {
                earliest_offset: 100,
                total_bytes: 103,
            },
        )
        .await?;
        if request.from_offset < 100 {
            write_message::<msg::ExecGap>(
                stream,
                &GapInfo {
                    from_offset: request.from_offset,
                    to_offset: 100,
                    reason: GapReason::ReplayOverflow,
                },
            )
            .await?;
        }
        if request.from_offset < 103 {
            write_message::<msg::ExecOutputChunk>(
                stream,
                &ExecOutputChunk {
                    from_offset: request.from_offset.max(100),
                    text: "END"[(request.from_offset.max(100) - 100) as usize..].into(),
                },
            )
            .await?;
        }
        write_message::<msg::ExecTerminal>(
            stream,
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
        let profile_output_bytes = state
            .exec_profile_output_bytes
            .load(std::sync::atomic::Ordering::Acquire);
        write_message::<msg::ReplayInfo>(
            stream,
            &ReplayInfo {
                earliest_offset: 0,
                total_bytes: if profile_output_bytes > 0 {
                    profile_output_bytes as u64
                } else if initial {
                    16
                } else {
                    5
                },
            },
        )
        .await?;
        if profile_output_bytes > 0 {
            let mut offset = request.from_offset;
            while offset < profile_output_bytes as u64 {
                let length = (profile_output_bytes as u64 - offset).min(16 * 1024) as usize;
                write_message::<msg::ExecOutputChunk>(
                    stream,
                    &ExecOutputChunk {
                        from_offset: offset,
                        text: "r".repeat(length),
                    },
                )
                .await?;
                offset += length as u64;
            }
            let finished = state
                .exec_profile_sessions
                .lock()
                .await
                .get(&request.daemon_session_id)
                .cloned()
                .context("profile session missing from stub daemon")?;
            let mut finished = finished.subscribe();
            while !*finished.borrow_and_update() {
                tokio::select! {
                    changed = finished.changed() => changed?,
                    frame = read_frame(stream) => { frame?; }
                }
            }
            write_message::<msg::ExecTerminal>(
                stream,
                &SourceTerminal {
                    final_offset: profile_output_bytes as u64,
                    outcome: SourceOutcome::Exited(ProcessExit::Code(0)),
                    wall_time_ms: 1,
                },
            )
            .await?;
            tokio::io::AsyncWriteExt::shutdown(stream).await?;
            return Ok(());
        }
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
                write_message::<msg::ExecOutputChunk>(
                    stream,
                    &ExecOutputChunk {
                        from_offset: start + skip as u64,
                        text: text[skip..].into(),
                    },
                )
                .await?;
                offset = end;
            }
        }
        write_message::<msg::ExecTerminal>(
            stream,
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
    let open: TranscriptOpen =
        message_codec::decode::<msg::TranscriptOpen>(body, stream.protocol_minor())?;
    if *state.transcript_rejected.borrow() == Some(MessageKind::TranscriptOpen) {
        state
            .transcript_open_calls
            .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
        remote_exec_mux::write_error(
            stream,
            &DomainError::new(
                RpcErrorCode::FileWriteFailed,
                "transcript archive open failed",
            ),
        )
        .await?;
        return Ok(());
    }
    let store = state
        .transcripts
        .get_or_try_init(|| {
            TranscriptStore::open_for_broker(
                TranscriptConfig {
                    dir: state.transcript_dir.path().to_path_buf(),
                    ..TranscriptConfig::default()
                },
                "00000000-0000-4000-8000-000000000001",
            )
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
    write_message::<msg::TranscriptOpenResult>(
        stream,
        &TranscriptOpenResult {
            path: opened.path.display().to_string(),
            received_offset: opened.received_offset,
            total_bytes: opened.total_bytes,
            earliest_offset: opened.earliest_offset,
            seal: opened.seal,
            gaps: Some(
                opened
                    .gaps
                    .into_iter()
                    .map(|gap| GapInfo {
                        from_offset: gap.from_offset,
                        to_offset: gap.to_offset,
                        reason: match gap.reason {
                            remote_exec_host::exec::transcript_store::TranscriptGapReason::TranscriptTrim => GapReason::TranscriptTrim,
                            remote_exec_host::exec::transcript_store::TranscriptGapReason::ReplayOverflow => GapReason::ReplayOverflow,
                            remote_exec_host::exec::transcript_store::TranscriptGapReason::SinkOutage => GapReason::SinkOutage,
                        },
                    })
                    .collect(),
            ),
        },
    )
    .await?;
    loop {
        let (kind, body) = read_frame(stream).await?;
        match kind {
            MessageKind::TranscriptAppendHeader => {
                let header = message_codec::decode::<msg::TranscriptAppendHeader>(
                    &body,
                    stream.protocol_minor(),
                )?;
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
                    .append(&open.public_session_id, header.from_offset, bytes)
                    .await?;
                state
                    .transcript_append_calls
                    .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
                wait_transcript_response(stream, &state, MessageKind::TranscriptAppendHeader)
                    .await?;
                let (earliest_offset, through_offset) =
                    store.offsets(&open.public_session_id).await?;
                write_message::<msg::TranscriptAck>(
                    stream,
                    &TranscriptAck {
                        earliest_offset,
                        through_offset,
                    },
                )
                .await?;
            }
            MessageKind::ExecGap => {
                let gap: GapInfo =
                    message_codec::decode::<msg::ExecGap>(&body, stream.protocol_minor())?;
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
                write_message::<msg::TranscriptAck>(
                    stream,
                    &TranscriptAck {
                        earliest_offset,
                        through_offset,
                    },
                )
                .await?;
            }
            MessageKind::TranscriptRead => {
                let request: TranscriptRead =
                    message_codec::decode::<msg::TranscriptRead>(&body, stream.protocol_minor())?;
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
                write_message::<msg::TranscriptReadResult>(
                    stream,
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
                let seal: TranscriptSeal =
                    message_codec::decode::<msg::TranscriptSeal>(&body, stream.protocol_minor())?;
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
                write_message::<msg::TranscriptSealed>(
                    stream,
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
