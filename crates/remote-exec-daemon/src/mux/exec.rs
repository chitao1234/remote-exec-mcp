//! Pushed exec session output streams.

use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;
use std::sync::Arc;

use remote_exec_host::exec::session::{
    SessionAttachment, SessionCreationInterest, SessionEvent, SessionOutput,
};
use remote_exec_mux::{
    FrameRead, MuxError, MuxStream, StreamAbortGuard, flush_frame, read_frame, write_message,
};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::id_tlv::value::CodecError;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    ExecControlResponse, ExecOpen, ExecOutputChunk, ExecRelease, ExecReleaseMode, ExecReleased,
    ExecResume, ExecTakeover, GapInfo, GapReason, ReplayInfo,
};
use tokio_util::sync::CancellationToken;

use super::reply;
use crate::AppState;

/// Metadata waits for the physical input lane before any request payload is
/// read. The host owns bounded writes and their native completion; this stream
/// task is registered with the runtime so reset/timeout can finish that work.
pub(crate) async fn serve_write(
    mut stream: MuxStream,
    start: remote_exec_proto::wire_contract::ExecWriteStart,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
    timeout: std::time::Duration,
) {
    let allow_legacy_interrupt_candidate = stream.protocol_minor() < 3;
    stream.set_raw_data_limit(start.content_bytes);
    let mut guard = stream.abort_guard();
    let started = tokio::time::Instant::now();
    let owner = match ownership.exec_owner(&broker_id) {
        Ok(owner) => owner,
        Err(error) => {
            reply::reject(&mut guard, &mut stream, &error, &cancel).await;
            return;
        }
    };
    let deadline = started + timeout.min(std::time::Duration::from_secs(5));
    let interest = CancellationToken::new();
    let _request = interest.clone().drop_guard();
    let preparing = remote_exec_host::exec::prepare_exec_input(
        state,
        start,
        allow_legacy_interrupt_candidate,
        owner,
        cancel.clone(),
        interest.clone(),
        deadline,
    );
    let input = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = preparing => result,
    };
    let mut input = match input {
        Ok(input) => input,
        Err(error) => {
            reply::reject(&mut guard, &mut stream, &error, &cancel).await;
            return;
        }
    };
    let result = loop {
        let frame = tokio::select! {
            biased;
            error = input.cancelled() => break Err(error),
            frame = remote_exec_mux::finite_input::read_input(&mut stream) => frame,
        };
        match frame {
            Ok(Some(bytes)) => {
                let closed = stream.abort_handle();
                let result = {
                    let writing = input.write_chunk(&bytes);
                    tokio::pin!(writing);
                    tokio::select! {
                        biased;
                        _ = closed.closed() => {
                            interest.cancel();
                            writing.await
                        },
                        result = &mut writing => result,
                    }
                };
                if let Err(error) = result {
                    break Err(error);
                }
            }
            Ok(None) => {
                // Yamux reads both peer FIN and reset as EOF. The response
                // direction is still open here, so full closure is cancellation.
                if stream.get_ref().get_ref().is_closed() {
                    interest.cancel();
                    break Err(DomainError::new(
                        RpcErrorCode::RequestTimeout,
                        "session input was cancelled",
                    ));
                }
                break Ok(());
            }
            Err(remote_exec_mux::FrameError::UnexpectedInput) => {
                break Err(DomainError::new(
                    RpcErrorCode::BadRequest,
                    "unexpected stdin data frame",
                )
                .with_extension("reason", ExtensionValue::string("unexpected_stdin_frame")));
            }
            Err(remote_exec_mux::FrameError::TooLarge) => {
                break Err(DomainError::new(
                    RpcErrorCode::BadRequest,
                    "stdin data frame exceeds its input limit",
                )
                .with_extension("reason", ExtensionValue::string("stdin_frame_limit")));
            }
            Err(error) => {
                break Err(DomainError::new(
                    RpcErrorCode::BadRequest,
                    format!("stdin stream failed: {error}"),
                )
                .with_extension("reason", ExtensionValue::string("invalid_stdin_stream")));
            }
        }
    };
    let response = match result {
        Ok(()) => input.finish().await,
        Err(error) => {
            input.abort().await;
            Err(error)
        }
    };
    if cancel.is_cancelled() {
        return;
    }
    match response {
        Ok(response) => {
            reply::success::<msg::ExecWriteResponse>(&mut guard, &mut stream, &response, &cancel)
                .await
        }
        Err(error) => reply::reject(&mut guard, &mut stream, &error, &cancel).await,
    }
}

struct OpenedOutput {
    stream: MuxStream,
    attach: ExecResume,
    output: SessionOutput,
    attachment: SessionAttachment,
    cancel: CancellationToken,
    guard: StreamAbortGuard,
}

pub(crate) async fn serve_open(
    stream: MuxStream,
    open: ExecOpen,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
    request_timeout: std::time::Duration,
) {
    // The registered task keeps ownership across takeover. Free the handshake
    // future before entering the output loop, which can outlive it by hours.
    let opened = match open {
        ExecOpen::Start(request) => {
            Box::pin(async move {
                let creation =
                    super::rpc::start_session(&state, request, &ownership, &broker_id, &cancel);
                prepare_start(
                    stream,
                    &state,
                    &cancel,
                    &ownership,
                    &broker_id,
                    request_timeout,
                    creation,
                )
                .await
            })
            .await
        }
        ExecOpen::Resume(resume) => {
            Box::pin(prepare_resume(
                stream, resume, state, cancel, ownership, broker_id,
            ))
            .await
        }
    };
    if let Some(opened) = opened {
        serve_output(opened).await;
    }
}

pub(crate) async fn authorize_source(
    state: &Arc<AppState>,
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
    id: &str,
) -> Result<Option<remote_exec_host::exec::session::SessionOutput>, DomainError> {
    state.authorized_exec_output(id, &ownership.exec_owner(broker_id)?)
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
    let owner = match ownership.exec_owner(&broker_id) {
        Ok(owner) => owner,
        Err(error) => {
            let _ = reply::send_error(&mut guard, &mut stream, &error).await;
            return;
        }
    };
    let offset = match release.mode {
        ExecReleaseMode::Committed(offset) => Some(offset),
        ExecReleaseMode::Abandon(_) => None,
    };
    let retirement = state.begin_exec_release_for_owner(
        &release.daemon_session_id,
        offset,
        owner,
        cancel.clone(),
    );
    let receipt = match tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        result = retirement => result,
    } {
        Ok(receipt) => receipt,
        Err(error) => {
            let _ = reply::send_error(&mut guard, &mut stream, &error).await;
            return;
        }
    };
    if let Some(receipt) = receipt {
        let result = tokio::select! {
            biased;
            _ = cancel.cancelled() => return,
            _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
            result = receipt.wait() => result,
        };
        if let Err(error) = result {
            let _ = reply::send_error(&mut guard, &mut stream, &error).await;
            return;
        }
    }
    if write_message::<msg::ExecReleased>(&mut stream, &ExecReleased {})
        .await
        .is_err()
    {
        return;
    }
    let _ = guard.finish_ref(&mut stream).await;
}

/// This task is registered with the host runtime before creating a process, so
/// dropping the connection dispatcher cannot interrupt provisional cleanup.
async fn prepare_start(
    mut stream: MuxStream,
    state: &AppState,
    cancel: &CancellationToken,
    ownership: &crate::ownership::Ownership,
    broker_id: &str,
    request_timeout: std::time::Duration,
    creation: impl std::future::Future<
        Output = Result<(ExecControlResponse, SessionCreationInterest), DomainError>,
    >,
) -> Option<OpenedOutput> {
    let minor = stream.protocol_minor();
    let mut guard = stream.abort_guard();
    let deadline = tokio::time::Instant::now() + request_timeout;
    let (response, creation_interest) = tokio::select! {
        biased;
        _ = cancel.cancelled() => return None,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return None,
        result = tokio::time::timeout_at(deadline, creation) => match result {
            Ok(Ok(response)) => response,
            Ok(Err(error)) => { let _ = reply::send_error(&mut guard, &mut stream, &error).await; return None; }
            Err(_) => { reject(&mut guard, &mut stream, RpcErrorCode::RequestTimeout, "exec start timed out").await; return None; }
        }
    };
    let session_id = response.daemon_session_id.clone();
    // Spawn may have begun before expiry or a connection replacement. The
    // creator still owns its late physical result and must not publish it.
    if cancel.is_cancelled() || ownership.owner_token(broker_id).is_err() {
        state.abandon_exec_session(&session_id).await;
        return None;
    }

    let output = state.session_output(&session_id).await?;
    let Some(attachment) = output.attach() else {
        state.abandon_exec_session(&session_id).await;
        return None;
    };
    let handoff = async {
        write_message::<msg::ExecOpened>(&mut stream, &response).await?;
        let (kind, body) = read_frame(&mut stream).await?;
        if kind != MessageKind::ExecTakeover {
            return Err(MuxError::Protocol(
                "exec start requires a takeover acknowledgement".into(),
            ));
        }
        let _: ExecTakeover = message_codec::decode::<msg::ExecTakeover>(&body, minor)?;
        ownership
            .owner_token(broker_id)
            .map_err(|error| MuxError::Protocol(error.to_string()))?;
        if cancel.is_cancelled() {
            return Err(MuxError::Protocol("connection lease has ended".into()));
        }
        Ok::<_, MuxError>(())
    };
    let accepted = tokio::select! {
        biased;
        _ = cancel.cancelled() => false,
        _ = output.cancelled() => false,
        result = tokio::time::timeout_at(deadline, handoff) => matches!(result, Ok(Ok(()))),
    };
    if !accepted {
        drop(attachment);
        state.abandon_exec_session(&session_id).await;
        return None;
    }
    drop(creation_interest);
    Some(OpenedOutput {
        stream,
        attach: ExecResume {
            daemon_session_id: session_id,
            from_offset: 0,
        },
        output,
        attachment,
        cancel: cancel.clone(),
        guard,
    })
}

/// Resume an output stream: replay window state, then live output.
async fn prepare_resume(
    mut stream: MuxStream,
    attach: ExecResume,
    state: Arc<AppState>,
    cancel: CancellationToken,
    ownership: crate::ownership::Ownership,
    broker_id: String,
) -> Option<OpenedOutput> {
    let mut guard = stream.abort_guard();
    let authorized = tokio::select! {
        biased;
        _ = cancel.cancelled() => return None,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return None,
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
            return None;
        }
        Err(error) => {
            let _ = reply::send_error(&mut guard, &mut stream, &error).await;
            return None;
        }
    };
    if cancel.is_cancelled() || stream.get_ref().get_ref().is_closed() {
        return None;
    }
    let Some(attachment) = output.attach() else {
        reject(
            &mut guard,
            &mut stream,
            RpcErrorCode::DaemonBusy,
            "session source cleanup is still in progress",
        )
        .await;
        return None;
    };

    let response = ExecControlResponse {
        daemon_session_id: attach.daemon_session_id.clone(),
        daemon_instance_id: state.daemon_instance_id().to_string(),
        warnings: Vec::new(),
    };
    if write_message::<msg::ExecOpened>(&mut stream, &response)
        .await
        .is_err()
    {
        return None;
    }
    Some(OpenedOutput {
        stream,
        attach,
        output,
        attachment,
        cancel,
        guard,
    })
}

async fn serve_output(opened: OpenedOutput) {
    use remote_exec_mux::FrameWrite;
    let OpenedOutput {
        stream,
        attach,
        output,
        attachment,
        cancel,
        mut guard,
    } = opened;
    let minor = stream.protocol_minor();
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
                        let Ok(progress) = message_codec::decode::<msg::ExecProgress>(&body, minor) else { break; };
                        if progress.through_offset > output.state().total_bytes { break; }
                        output.acknowledge(progress.through_offset).await;
                    }
                    Err(remote_exec_mux::FrameError::Eof) => input_closed = true,
                    _ => break,
                }
            }
            result = flush_frame(&mut writer), if pending.is_some() => {
                if let Err(error) = result {
                    tracing::debug!(%error, session_id = %attach.daemon_session_id, "exec output transport failed");
                    break;
                }
                if matches!(pending.take(), Some(MessageKind::ExecTerminal | MessageKind::ExecReadFailure)) {
                    if let Err(error) = guard.finish_terminal_ref(&mut writer).await {
                        tracing::debug!(%error, "exec terminal FIN cleanup failed");
                    }
                    return;
                }
            }
            event = tail.recv(), if pending.is_none() => {
                let Some(event) = event else { break; };
                let mut message = match encode_event(event, minor) {
                    Ok(frame) => frame,
                    Err(error) => {
                        let error = DomainError::internal(RpcErrorCode::Internal,
                            format!("failed to encode exec output event: {error}"))
                            .with_operation("exec_output_encode");
                        reply::report_failure("exec_output_encode", &error);
                        match message_codec::encode::<msg::ExecReadFailure>(
                            &remote_exec_proto::wire_contract::ExecReadFailure {
                                error: remote_exec_mux::domain_to_wire(&error),
                                known_terminal: output.state().terminal,
                            }, minor) {
                            Ok(message) => message.into(),
                            Err(error) => {
                                tracing::error!(%error, "failed to encode exec read failure");
                                break;
                            }
                        }
                    }
                };
                let kind = message.kind();
                if let Err(error) = writer.enqueue_owned_frame(kind, message.body_mut()) {
                    tracing::error!(%error, session_id = %attach.daemon_session_id,
                        "exec output frame admission failed");
                    break;
                }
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
    let _ = reply::send_error(guard, stream, &error).await;
}

fn encode_event(
    event: SessionEvent,
    minor: u16,
) -> Result<message_codec::OwnedMessage, CodecError> {
    let message = match event {
        SessionEvent::ReplayInfo(snapshot) => message_codec::encode::<msg::ReplayInfo>(
            &ReplayInfo {
                earliest_offset: snapshot.earliest_offset,
                total_bytes: snapshot.total_bytes,
            },
            minor,
        ),
        SessionEvent::Output { from_offset, text } => {
            return message_codec::encode_owned::<msg::ExecOutputChunk>(
                ExecOutputChunk { from_offset, text },
                minor,
            );
        }
        SessionEvent::Gap {
            from_offset,
            to_offset,
        } => message_codec::encode::<msg::ExecGap>(
            &GapInfo {
                from_offset,
                to_offset,
                reason: GapReason::ReplayOverflow,
            },
            minor,
        ),
        SessionEvent::Terminal(terminal) => {
            message_codec::encode::<msg::ExecTerminal>(&terminal.into(), minor)
        }
        SessionEvent::ReadFailure(failure) => {
            message_codec::encode::<msg::ExecReadFailure>(&failure, minor)
        }
    };
    message.map(Into::into)
}

#[cfg(all(test, any(unix, windows)))]
mod tests {
    use super::*;
    use remote_exec_proto::rpc::ExecStartRequest;
    use std::time::Duration;

    #[tokio::test]
    async fn cancellation_after_spawn_reclaims_the_unpublished_exec_source() {
        check_spawn_cancel(false).await;
    }

    #[tokio::test]
    async fn owner_expiry_after_spawn_reclaims_the_unpublished_exec_source() {
        check_spawn_cancel(true).await;
    }

    async fn check_spawn_cancel(expire_owner: bool) {
        let dir = tempfile::tempdir().unwrap();
        let config: crate::config::DaemonConfig = serde_json::from_value(serde_json::json!({
            "target": "spawn-cancel", "daemon_id": "spawn-cancel",
            "default_workdir": dir.path(), "max_open_sessions": 1,
            "exec_replay": { "dir": dir.path().join("replay") },
        }))
        .unwrap();
        let state = Arc::new(remote_exec_host::build_runtime_state((&config).into()).unwrap());
        let ledger = crate::ownership::Ownership::new(Default::default());
        let owner = crate::ownership::BrokerOwner::new("broker");
        let ownership = ledger.bind(owner.clone());
        let request = || ExecStartRequest {
            cmd: if cfg!(windows) {
                "ping -n 20 127.0.0.1 >nul"
            } else {
                "exec sleep 30"
            }
            .into(),
            workdir: None,
            shell: None,
            tty: false,
            login: Some(false),
        };
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, _, _) = remote_exec_mux::start_client(Box::new(client_io), Default::default());
        let (_server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server_io), Default::default());
        let mut peer = client.open_stream().await.unwrap();
        write_message::<msg::ExecOpen>(&mut peer, &ExecOpen::Start(request()))
            .await
            .unwrap();
        let mut stream = inbound.recv().await.unwrap();
        assert_eq!(
            read_frame(&mut stream).await.unwrap().0,
            MessageKind::ExecOpen
        );
        let cancel = CancellationToken::new();
        let mut spawned = None;
        let creation = async {
            let result =
                super::super::rpc::start_session(&state, request(), &ownership, "broker", &cancel)
                    .await?;
            // Cancel in the poll returning the physical spawn result, before
            // the caller can publish ExecOpened or receive a takeover.
            let id = &result.0.daemon_session_id;
            let output = state.session_output(id).await.unwrap();
            assert!(!output.state().finished());
            spawned = Some((id.clone(), output));
            if expire_owner {
                ownership.expire(&owner);
            } else {
                cancel.cancel();
            }
            Ok(result)
        };
        let deadline = Duration::from_secs(5);
        let opened = tokio::time::timeout(
            deadline,
            prepare_start(
                stream, &state, &cancel, &ownership, "broker", deadline, creation,
            ),
        )
        .await
        .expect("unpublished process cleanup must complete");
        assert!(opened.is_none());
        let (id, output) = spawned.expect("a real process must have started");
        assert!(state.session_output(&id).await.is_none());
        assert!(
            state
                .exec_session_ids_for_owner(&owner.token)
                .await
                .is_empty()
        );
        tokio::time::timeout(deadline, output.cancelled())
            .await
            .unwrap();
        assert!(
            tokio::time::timeout(deadline, read_frame(&mut peer))
                .await
                .unwrap()
                .is_err()
        );

        let active = CancellationToken::new();
        let (next, creation) =
            super::super::rpc::start_session(&state, request(), &ledger, "another-broker", &active)
                .await
                .unwrap();
        drop(creation);
        state.abandon_exec_session(&next.daemon_session_id).await;
        state.join_background_tasks().await;
    }
}
