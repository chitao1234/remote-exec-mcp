//! Daemon-side yamux transfer streams.
//!
//! A source daemon serves `ExportOpen`: it reports roots, waits for the
//! destination's `TransferAccept`, then streams entries. A destination daemon
//! serves `ImportOpen`: it resolves placement, returns `TransferAccept`, then
//! writes the incoming entry stream.

use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;
use std::sync::Arc;
use std::task::Poll;

use remote_exec_host::TransferError;
use remote_exec_host::transfer::stream::{
    ExportEvent, ExportStream, TransferContext, prepare_export, prepare_import, stream_export,
};
use remote_exec_mux::{FrameWrite, MuxStream, StreamAbortGuard, read_frame, write_message};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::id_tlv::value::CodecError;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::transfer::{TransferFailure, TransferReply};
use remote_exec_proto::wire_contract::{
    EntryEnd, ExportOpen, ImportOpen, RootStart, Roots, TransferAccept, TransferComplete,
};
use tokio_util::sync::CancellationToken;

use crate::AppState;

pub(crate) async fn serve_export(
    mut stream: MuxStream,
    open: ExportOpen,
    state: Arc<AppState>,
    cancel: CancellationToken,
) {
    let minor = stream.protocol_minor();
    let mut guard = stream.abort_guard();
    let context = TransferContext::from_state(&state);
    let preparation = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        prepared = prepare_export(&context, open.sources, open.symlink_mode, open.exclude) => prepared,
    };
    let prepared = match preparation {
        Ok(prepared) => prepared,
        Err(error) => {
            reject_transfer(&mut guard, &mut stream, error).await;
            return;
        }
    };
    let roots = Roots {
        source_endpoint_id: prepared.source_endpoint_id.clone(),
        roots: prepared.roots.clone(),
        compression: open.compression,
    };
    if write_message::<msg::Roots>(&mut stream, &roots)
        .await
        .is_err()
    {
        return;
    }

    let received = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        frame = read_frame(&mut stream) => frame,
    };
    let accept: TransferAccept = match received {
        Ok((MessageKind::TransferAccept, body)) => {
            match message_codec::decode::<msg::TransferAccept>(&body, minor) {
                Ok(accept) => accept,
                Err(error) => {
                    reject_invalid(
                        &mut guard,
                        &mut stream,
                        "invalid_transfer_accept",
                        &format!("invalid transfer accept: {error}"),
                    )
                    .await;
                    return;
                }
            }
        }
        Ok((MessageKind::Error, body)) => {
            if let Err(error) = log_remote_error(&body, minor) {
                reject_invalid(
                    &mut guard,
                    &mut stream,
                    "invalid_transfer_error",
                    &format!("invalid transfer error: {error}"),
                )
                .await;
            } else {
                let _ = guard.finish_ref(&mut stream).await;
            }
            return;
        }
        Ok((kind, _)) => {
            reject_invalid(
                &mut guard,
                &mut stream,
                "expected_transfer_accept",
                &format!("expected transfer accept, received {}", kind.name()),
            )
            .await;
            return;
        }
        Err(error) => {
            tracing::debug!(%error, "transfer export accept read failed");
            return;
        }
    };

    if cancel.is_cancelled() || stream.get_ref().get_ref().is_closed() {
        return;
    }
    let events = stream_export(prepared, accept.root_plan, accept.compression);
    send_export_events(stream, guard, events, cancel).await;
}

async fn send_export_events(
    mut stream: MuxStream,
    mut guard: StreamAbortGuard,
    mut events: ExportStream,
    cancel: CancellationToken,
) {
    let minor = stream.protocol_minor();
    enum Sending {
        Idle,
        Frame,
        Complete,
    }
    enum Step {
        Progress(remote_exec_mux::duplex::DuplexProgress),
        Event(Option<Result<ExportEvent, TransferError>>),
        Reset,
    }
    let mut sending = Sending::Idle;
    let mut peer_fin = false;
    loop {
        let step = tokio::select! {
            biased;
            _ = cancel.cancelled() => break,
            step = std::future::poll_fn(|cx| {
                if stream.get_ref().get_ref().poll_closed(cx).is_ready() {
                    return Poll::Ready(Step::Reset);
                }
                if let Poll::Ready(progress) = remote_exec_mux::duplex::poll_duplex(&mut stream, cx, !peer_fin) {
                    return Poll::Ready(Step::Progress(progress));
                }
                if !matches!(sending, Sending::Idle) { return Poll::Pending; }
                events.poll_recv(cx).map(Step::Event)
            }) => step,
        };
        let event = match step {
            Step::Reset => break,
            Step::Progress(progress) => {
                if let Some(result) = progress.flushed {
                    if result.is_err() {
                        break;
                    }
                    if matches!(sending, Sending::Complete) {
                        let _ = guard.finish_ref(&mut stream).await;
                        return;
                    }
                    sending = Sending::Idle;
                }
                match progress.frame {
                    None => continue,
                    Some(Err(remote_exec_mux::FrameError::Eof)) => {
                        peer_fin = true;
                        continue;
                    }
                    Some(Err(remote_exec_mux::FrameError::Io(_))) => break,
                    Some(Ok((MessageKind::Error, body)))
                        if log_remote_error(&body, minor).is_ok() =>
                    {
                        events.stop().await;
                        let _ = guard.finish_ref(&mut stream).await;
                        return;
                    }
                    Some(frame) => {
                        events.stop().await;
                        if !matches!(sending, Sending::Idle)
                            && remote_exec_mux::flush_frame(&mut stream).await.is_err()
                        {
                            return;
                        }
                        let (reason, message) = match frame {
                            Ok((kind, _)) => (
                                "unexpected_transfer_export_frame",
                                format!("unexpected transfer export frame {}", kind.name()),
                            ),
                            Err(error) => (
                                "invalid_transfer_export_input",
                                format!("invalid transfer export input: {error}"),
                            ),
                        };
                        reject_invalid(&mut guard, &mut stream, reason, &message).await;
                        return;
                    }
                }
            }
            Step::Event(Some(event)) => event,
            Step::Event(None) => {
                reject_transfer(
                    &mut guard,
                    &mut stream,
                    TransferError::internal("transfer export stream ended unexpectedly"),
                )
                .await;
                return;
            }
        };
        let frame = match event {
            Ok(ExportEvent::RootStart { root_index, name }) => {
                message_codec::encode::<msg::RootStart>(&RootStart { root_index, name }, minor)
                    .map(message_codec::EncodedMessage::into_parts)
            }
            Ok(ExportEvent::EntryStart(entry)) => {
                message_codec::encode::<msg::EntryStart>(&entry, minor)
                    .map(message_codec::EncodedMessage::into_parts)
            }
            Ok(ExportEvent::Data(bytes)) => Ok((MessageKind::RawData, bytes)),
            Ok(ExportEvent::EntryEnd) => {
                message_codec::encode::<msg::EntryEnd>(&EntryEnd {}, minor)
                    .map(message_codec::EncodedMessage::into_parts)
            }
            Ok(ExportEvent::Complete {
                entries,
                bytes,
                warnings,
            }) => {
                sending = Sending::Complete;
                message_codec::encode::<msg::TransferComplete>(
                    &TransferComplete {
                        entries,
                        bytes,
                        files: 0,
                        directories: 0,
                        destination_state:
                            remote_exec_proto::wire_contract::DestinationState::Merged,
                        committed_roots: Vec::new(),
                        warnings,
                    },
                    minor,
                )
                .map(message_codec::EncodedMessage::into_parts)
            }
            Err(error) => {
                reject_transfer(&mut guard, &mut stream, error).await;
                return;
            }
        };
        let Ok((kind, body)) = frame else {
            reject_transfer(
                &mut guard,
                &mut stream,
                TransferError::internal("unable to encode transfer event"),
            )
            .await;
            return;
        };
        if stream
            .enqueue_owned_frame(
                kind,
                &mut remote_exec_proto::message_codec::MessageBody::new(body),
            )
            .is_err()
        {
            break;
        }
        if !matches!(sending, Sending::Complete) {
            sending = Sending::Frame;
        }
    }
    events.stop().await;
}

pub(crate) async fn serve_import(
    mut stream: MuxStream,
    open: ImportOpen,
    state: Arc<AppState>,
    cancel: CancellationToken,
) {
    let minor = stream.protocol_minor();
    let mut guard = stream.abort_guard();
    let context = TransferContext::from_state(&state);
    let prepared = tokio::select! {
        biased;
        _ = cancel.cancelled() => return,
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return,
        prepared = prepare_import(&context, open) => prepared,
    };
    let (accept, writer) = match prepared {
        Ok(prepared) => prepared,
        Err(error) => {
            reject_import_failure(&mut guard, &mut stream, error).await;
            return;
        }
    };
    let accepted = tokio::select! {
        biased;
        _ = cancel.cancelled() => false,
        result = write_message::<msg::TransferAccept>(&mut stream, &accept) => result.is_ok(),
    };
    if !accepted {
        return;
    }
    enum InputStep {
        Cancelled,
        Frame(Result<remote_exec_mux::FramePiece, remote_exec_mux::FrameError>),
        WriterEnded(Result<TransferComplete, TransferFailure>),
    }
    loop {
        let step = tokio::select! {
            biased;
            _ = cancel.cancelled() => InputStep::Cancelled,
            outcome = writer.completed() => InputStep::WriterEnded(outcome),
            frame = remote_exec_mux::read_frame_piece(&mut stream) => InputStep::Frame(frame),
        };
        let frame = match step {
            InputStep::Cancelled => break,
            InputStep::WriterEnded(outcome) => {
                reject_import_failure(&mut guard, &mut stream, import_writer_ended(outcome)).await;
                return;
            }
            InputStep::Frame(frame) => frame,
        };
        let piece = match frame {
            Ok(piece) => piece,
            Err(remote_exec_mux::FrameError::Io(_)) => break,
            Err(error) => {
                let error = writer
                    .fail(DomainError::new(
                        RpcErrorCode::BadRequest,
                        format!("transfer input ended before completion: {error}"),
                    ))
                    .await;
                reject_import_failure(&mut guard, &mut stream, error).await;
                return;
            }
        };
        let result = tokio::select! {
            biased;
            _ = cancel.cancelled() => break,
            _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => break,
            result = async {
                let kind = piece.kind;
                if let Err(error) = apply_import_frame(&writer, piece, minor).await {
                    return Err(writer.fail(error).await);
                }
                if kind == MessageKind::TransferComplete {
                    return writer.finish().await.map(Some);
                }
                Ok(None)
            } => result,
        };
        match result {
            Ok(Some(summary)) => {
                if write_message::<msg::TransferComplete>(&mut stream, &summary)
                    .await
                    .is_err()
                {
                    return;
                }
                let _ = guard.finish_ref(&mut stream).await;
                return;
            }
            Ok(None) => {}
            Err(error) => {
                reject_import_failure(&mut guard, &mut stream, error).await;
                return;
            }
        }
    }
    writer.cancel();
    let _ = writer.completed().await;
}

fn import_writer_ended(outcome: Result<TransferComplete, TransferFailure>) -> TransferFailure {
    match outcome {
        Err(error) => error,
        Ok(summary) => TransferFailure::with_snapshot(
            DomainError::new(
                RpcErrorCode::TransferFailed,
                "transfer writer completed before the input stream",
            ),
            summary,
        ),
    }
}

async fn apply_import_frame(
    writer: &remote_exec_host::transfer::stream::ImportWriter,
    piece: remote_exec_mux::FramePiece,
    minor: u16,
) -> Result<(), DomainError> {
    fn invalid_message(error: CodecError) -> DomainError {
        DomainError::new(
            RpcErrorCode::BadRequest,
            format!("invalid transfer message: {error}"),
        )
    }
    fn decode<M: remote_exec_proto::generated::messages::TlvMessage>(
        body: &[u8],
        minor: u16,
    ) -> Result<M::Payload, DomainError> {
        message_codec::decode::<M>(body, minor).map_err(invalid_message)
    }
    let remote_exec_mux::FramePiece {
        kind,
        body,
        body_bytes,
        first,
        end,
    } = piece;
    match kind {
        MessageKind::RootStart => {
            let frame = decode::<msg::RootStart>(&body, minor)?;
            writer.begin_root(frame.root_index, frame.name).await
        }
        MessageKind::EntryStart => {
            let entry = decode::<msg::EntryStart>(&body, minor)?;
            writer.begin_entry(entry).await
        }
        MessageKind::RawData => writer.queue_data_piece(body, body_bytes, first, end).await,
        MessageKind::EntryEnd => {
            let _: EntryEnd = decode::<msg::EntryEnd>(&body, minor)?;
            writer.end_entry().await
        }
        MessageKind::TransferComplete => {
            let _: TransferComplete = decode::<msg::TransferComplete>(&body, minor)?;
            Ok(())
        }
        MessageKind::Error => Err(TransferReply::decode(&body, minor)
            .map_err(invalid_message)?
            .into_cause()),
        other => Err(DomainError::new(
            RpcErrorCode::BadRequest,
            format!("unexpected transfer frame {}", other.name()),
        )),
    }
}

async fn reject_transfer(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    error: impl Into<DomainError>,
) {
    let _ = super::reply::send_error(guard, stream, &error.into()).await;
}

async fn reject_import_failure(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    failure: TransferFailure,
) {
    super::reply::report_failure("transfer_import", &failure.cause);
    let reply = failure.into_error_reply();
    if write_message::<msg::Error>(stream, &reply).await.is_ok() {
        let _ = guard.finish_terminal_ref(stream).await;
    }
}

async fn reject_invalid(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    reason: &str,
    message: &str,
) {
    reject_transfer(
        guard,
        stream,
        DomainError::new(RpcErrorCode::BadRequest, message)
            .with_extension("reason", ExtensionValue::string(reason)),
    )
    .await;
}

fn log_remote_error(body: &[u8], minor: u16) -> Result<(), CodecError> {
    let error = TransferReply::decode(body, minor)?.into_cause();
    tracing::debug!(code = %error.code.as_str(), message = %error.message, "peer reported a transfer error");
    Ok(())
}

#[cfg(test)]
mod export_terminal_tests {
    use super::*;

    #[tokio::test]
    async fn producer_eof_without_completion_has_a_typed_error() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, _, _) = remote_exec_mux::start_client(Box::new(client_io), Default::default());
        let (_server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server_io), Default::default());
        let mut peer = client.open_stream().await.unwrap();
        remote_exec_mux::write_frame(&mut peer, MessageKind::RawData, b"start")
            .await
            .unwrap();
        let mut stream = inbound.recv().await.unwrap();
        assert_eq!(
            read_frame(&mut stream).await.unwrap().0,
            MessageKind::RawData
        );
        let context = TransferContext {
            daemon_id: "00000000-0000-4000-8000-0000000000a1".into(),
            daemon_instance_id: "instance".into(),
            windows_posix_root: None,
            sandbox: None,
            limits: Default::default(),
            supports_compression: true,
        };
        let prepared = prepare_export(
            &context,
            Vec::new(),
            remote_exec_proto::transfer::TransferSymlinkMode::Preserve,
            Vec::new(),
        )
        .await
        .unwrap();
        let mut events = stream_export(
            prepared,
            Vec::new(),
            remote_exec_proto::transfer::TransferCompression::None,
        );
        assert!(matches!(
            events.recv().await,
            Some(Ok(ExportEvent::Complete { .. }))
        ));
        assert!(events.recv().await.is_none());
        let guard = stream.abort_guard();
        send_export_events(stream, guard, events, CancellationToken::new()).await;
        let (kind, body) = read_frame(&mut peer).await.unwrap();
        assert_eq!(kind, MessageKind::Error);
        let error = message_codec::decode::<msg::Error>(&body, peer.protocol_minor()).unwrap();
        let error = remote_exec_mux::wire_to_domain(&error);
        assert_eq!(error.code.as_str(), RpcErrorCode::Internal.wire_value());
        assert_eq!(error.message, "transfer export stream ended unexpectedly");
        assert!(matches!(
            read_frame(&mut peer).await,
            Err(remote_exec_mux::FrameError::Eof)
        ));
    }
}
