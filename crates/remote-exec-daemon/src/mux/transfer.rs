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
    ExportEvent, TransferContext, prepare_export, prepare_import, stream_export,
};
use remote_exec_mux::{
    FrameRead, FrameWrite, MuxStream, StreamAbortGuard, read_frame, write_message,
};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::id_tlv::value::CodecError;
use remote_exec_proto::rpc::RpcErrorCode;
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
    let mut events = stream_export(prepared, accept.root_plan.clone(), accept.compression);
    enum Sending {
        Idle,
        Frame,
        Complete,
    }
    enum Step {
        Input(Result<(MessageKind, Vec<u8>), remote_exec_mux::FrameError>),
        Event(Option<Result<ExportEvent, TransferError>>),
        Flushed(Result<(), remote_exec_mux::FrameError>),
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
                if !peer_fin {
                    if let Poll::Ready(frame) = std::pin::Pin::new(&mut stream).poll_frame(cx) {
                        return Poll::Ready(Step::Input(frame));
                    }
                }
                if !matches!(sending, Sending::Idle) {
                    return std::pin::Pin::new(&mut stream).poll_flush_frame(cx).map(Step::Flushed);
                }
                events.poll_recv(cx).map(Step::Event)
            }) => step,
        };
        let event = match step {
            Step::Reset | Step::Flushed(Err(_)) => break,
            Step::Flushed(Ok(())) => {
                if matches!(sending, Sending::Complete) {
                    let _ = guard.finish_ref(&mut stream).await;
                    return;
                }
                sending = Sending::Idle;
                continue;
            }
            Step::Input(Err(remote_exec_mux::FrameError::Eof)) => {
                // The request direction may FIN after Accept. The output
                // direction remains available until our terminal result.
                peer_fin = true;
                continue;
            }
            Step::Input(Err(remote_exec_mux::FrameError::Io(_))) => break,
            Step::Input(Ok((MessageKind::Error, body)))
                if log_remote_error(&body, minor).is_ok() =>
            {
                events.stop().await;
                let _ = guard.finish_ref(&mut stream).await;
                return;
            }
            Step::Input(frame) => {
                events.stop().await;
                if !matches!(sending, Sending::Idle)
                    && remote_exec_mux::flush_frame(&mut stream).await.is_err()
                {
                    return;
                }
                let reason = match frame {
                    Ok((kind, _)) => format!("unexpected transfer export frame {}", kind.name()),
                    Err(error) => format!("invalid transfer export input: {error}"),
                };
                reject_invalid(&mut guard, &mut stream, &reason).await;
                return;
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
            reject_transfer(&mut guard, &mut stream, error).await;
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
    loop {
        let frame = tokio::select! {
            biased;
            _ = cancel.cancelled() => break,
            frame = read_frame(&mut stream) => frame,
        };
        let (kind, body) = match frame {
            Ok(frame) => frame,
            Err(remote_exec_mux::FrameError::Io(_)) => break,
            Err(error) => {
                let error = writer
                    .fail(DomainError::new(
                        RpcErrorCode::BadRequest,
                        format!("transfer input ended before completion: {error}"),
                    ))
                    .await;
                reject_transfer(&mut guard, &mut stream, error).await;
                return;
            }
        };
        let result = tokio::select! {
            biased;
            _ = cancel.cancelled() => break,
            _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => break,
            result = apply_import_frame(&writer, kind, body, minor) => result,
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
                let error = writer.fail(error).await;
                reject_transfer(&mut guard, &mut stream, error).await;
                return;
            }
        }
    }
    writer.cancel();
    let _ = writer.completed().await;
}

async fn apply_import_frame(
    writer: &remote_exec_host::transfer::stream::ImportWriter,
    kind: MessageKind,
    body: Vec<u8>,
    minor: u16,
) -> Result<Option<TransferComplete>, DomainError> {
    fn decode<M: remote_exec_proto::generated::messages::TlvMessage>(
        body: &[u8],
        minor: u16,
    ) -> Result<M::Payload, DomainError> {
        message_codec::decode::<M>(body, minor).map_err(|error| {
            DomainError::new(
                RpcErrorCode::BadRequest,
                format!("invalid transfer message: {error}"),
            )
        })
    }
    match kind {
        MessageKind::RootStart => {
            let frame = decode::<msg::RootStart>(&body, minor)?;
            writer.begin_root(frame.root_index, frame.name).await?;
        }
        MessageKind::EntryStart => {
            writer
                .begin_entry(decode::<msg::EntryStart>(&body, minor)?)
                .await?
        }
        MessageKind::RawData => writer.write_data(body).await?,
        MessageKind::EntryEnd => {
            let _: EntryEnd = decode::<msg::EntryEnd>(&body, minor)?;
            writer.end_entry().await?;
        }
        MessageKind::TransferComplete => {
            let _: TransferComplete = decode::<msg::TransferComplete>(&body, minor)?;
            return writer.finish().await.map(Some);
        }
        MessageKind::Error => {
            let error: remote_exec_proto::wire_contract::Error =
                decode::<msg::Error>(&body, minor)?;
            return Err(remote_exec_proto::transfer::error_from_wire(&error));
        }
        other => {
            return Err(DomainError::new(
                RpcErrorCode::BadRequest,
                format!("unexpected transfer frame {}", other.name()),
            ));
        }
    }
    Ok(None)
}

async fn reject_transfer(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    error: impl Into<DomainError>,
) {
    let _ = guard.reject_ref(stream, &error.into()).await;
}

async fn reject_invalid(guard: &mut StreamAbortGuard, stream: &mut MuxStream, message: &str) {
    reject_transfer(
        guard,
        stream,
        DomainError::new(RpcErrorCode::BadRequest, message),
    )
    .await;
}

fn log_remote_error(body: &[u8], minor: u16) -> Result<(), CodecError> {
    let error: remote_exec_proto::wire_contract::Error =
        message_codec::decode::<msg::Error>(body, minor)?;
    let error = remote_exec_proto::transfer::error_from_wire(&error);
    tracing::debug!(code = %error.code.as_str(), message = %error.message, "peer reported a transfer error");
    Ok(())
}
