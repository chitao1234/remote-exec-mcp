//! One coordinator owns each transfer, its cancellation, and both framed streams.

use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;
use std::sync::Arc;
use std::task::Poll;
use std::time::Duration;

use remote_exec_mux::{FrameError, FrameRead, FrameWrite};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::generated::messages::TlvMessage;
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::public::{TransferDestinationMode, TransferEndpoint};
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::transfer::{
    TransferCompression, TransferDestinationSymlinkMode, TransferSourceType,
};
use remote_exec_proto::wire_contract::{
    DestinationState, ExportOpen, ImportOpen, Root, RootKind, TransferAccept, TransferComplete,
    TransferMode,
};
use tokio::time::Instant;
use tokio_util::sync::CancellationToken;

use crate::daemon_client::DaemonClientError;
use crate::daemon_link::DaemonLink;

use super::TransferPlanRequest;

pub(super) struct StreamTransferOutcome {
    pub(super) source_type: TransferSourceType,
    pub(super) complete: TransferComplete,
    pub(super) accept: TransferAccept,
}

#[derive(Clone)]
struct Endpoint {
    link: Arc<DaemonLink>,
    deadline: Instant,
    cleanup_timeout: Duration,
}

pub(super) async fn execute_stream_transfer(
    state: &crate::BrokerState,
    request: &TransferPlanRequest,
    cancel: CancellationToken,
) -> anyhow::Result<StreamTransferOutcome> {
    let source_target = request
        .sources
        .first()
        .ok_or_else(|| invalid_input("transfer requires at least one source"))?
        .target
        .as_str();
    if request
        .sources
        .iter()
        .any(|source| source.target != source_target)
    {
        return Err(invalid_input("all transfer sources must name the same target").into());
    }
    let destination_target = request.requested_destination.target.as_str();
    if source_target == destination_target
        && request
            .sources
            .iter()
            .any(|source| source.path == request.requested_destination.path)
    {
        return Err(invalid_input("source and destination must differ").into());
    }

    let (source_endpoint, destination_endpoint) = tokio::select! {
        _ = cancel.cancelled() => return Err(cancelled().into()),
        endpoints = async {
            if source_target == destination_target {
                let endpoint = endpoint(state, source_target, "source").await?;
                Ok((endpoint.clone(), endpoint))
            } else {
                tokio::try_join!(
                    endpoint(state, source_target, "source"),
                    endpoint(state, destination_target, "destination")
                )
            }
        } => endpoints?,
    };
    if request.destination_symlink_mode == TransferDestinationSymlinkMode::Follow
        && destination_endpoint.link.protocol_minor()
            < remote_exec_proto::transfer::TRANSFER_DESTINATION_SYMLINK_MODE_MINOR
    {
        return Err(transfer_failure(
            RpcErrorCode::TransferDestinationUnsupported,
            "destination",
            "setup",
            "destination_symlink_mode_unsupported",
        )
        .with_target(destination_target)
        .into());
    }
    let compression = if state.enable_transfer_compression
        && source_endpoint.link.supports_transfer_compression()
        && destination_endpoint.link.supports_transfer_compression()
    {
        TransferCompression::Zstd
    } else {
        TransferCompression::None
    };
    let export_open = ExportOpen {
        transfer_id: uuid::Uuid::new_v4().to_string(),
        sources: request
            .sources
            .iter()
            .map(|source| source.path.clone())
            .collect(),
        symlink_mode: request.symlink_mode,
        exclude: request.exclude.clone(),
        compression,
    };
    let (mut source, roots) = tokio::select! {
        _ = cancel.cancelled() => return Err(cancelled().into()),
        result = source_endpoint.link.open_transfer_export(&export_open, source_endpoint.deadline) => {
            result.map_err(|error| client_error(error, "source", "setup"))?
        }
    };
    let source_abort = source.take_abort_guard();
    let source_type = source_type(&request.sources, &roots.roots);
    let import_open = ImportOpen {
        transfer_id: export_open.transfer_id,
        destination: request.requested_destination.path.clone(),
        mode: transfer_mode(&request.destination_mode),
        overwrite: request.overwrite,
        create_parent: request.create_parent,
        roots: roots.roots,
        source_endpoint_id: roots.source_endpoint_id,
        compression: roots.compression,
        destination_symlink_mode: Some(request.destination_symlink_mode),
    };
    let (mut destination, accept) = tokio::select! {
        _ = cancel.cancelled() => return Err(unconfirmed(cancelled(), None).into()),
        result = destination_endpoint.link.open_transfer_import(&import_open, destination_endpoint.deadline) => {
            result.map_err(|error| {
                let authoritative = matches!(&error, DaemonClientError::Rpc { .. });
                let error = client_error(error, "destination", "setup");
                if authoritative { error } else { unconfirmed(error, None) }
            })?
        }
    };
    let destination_abort = destination.take_abort_guard();
    let complete = relay(
        source,
        destination,
        &accept,
        cancel,
        destination_endpoint.cleanup_timeout,
    )
    .await?;
    source_abort.disarm();
    destination_abort.disarm();
    Ok(StreamTransferOutcome {
        source_type,
        complete,
        accept,
    })
}

enum Event {
    Destination(Result<(MessageKind, Vec<u8>), FrameError>),
    Source(Result<(MessageKind, Vec<u8>), FrameError>),
    DestinationFlushed(Result<(), FrameError>),
    SourceFlushed(Result<(), FrameError>),
}

/// Poll both directions of the destination without splitting ownership or
/// placing a reader task between the coordinator and its framed state.
async fn next_event<S: FrameRead + FrameWrite, D: FrameRead + FrameWrite>(
    source: &mut Option<S>,
    destination: &mut D,
) -> Event {
    std::future::poll_fn(|cx| {
        if let Poll::Ready(progress) = remote_exec_mux::duplex::poll_duplex(destination, cx, true) {
            // A destination terminal fixes its outcome even if its request
            // direction failed in the same poll.
            if matches!(
                &progress.frame,
                Some(Ok((MessageKind::TransferComplete | MessageKind::Error, _)))
            ) {
                return Poll::Ready(Event::Destination(progress.frame.unwrap()));
            }
            if let Some(Err(error)) = progress.flushed {
                return Poll::Ready(Event::DestinationFlushed(Err(error)));
            }
            if let Some(frame) = progress.frame {
                return Poll::Ready(Event::Destination(frame));
            }
            return Poll::Ready(Event::DestinationFlushed(Ok(())));
        }
        if let Some(source) = source {
            let read = !source.frame_pending() && !destination.frame_pending();
            if let Poll::Ready(progress) = remote_exec_mux::duplex::poll_duplex(source, cx, read) {
                if let Some(Err(error)) = progress.flushed {
                    return Poll::Ready(Event::SourceFlushed(Err(error)));
                }
                if let Some(frame) = progress.frame {
                    return Poll::Ready(Event::Source(frame));
                }
                return Poll::Ready(Event::SourceFlushed(Ok(())));
            }
        }
        Poll::Pending
    })
    .await
}

async fn relay<
    S: FrameRead + FrameWrite + tokio::io::AsyncWrite,
    D: FrameRead + FrameWrite + tokio::io::AsyncWrite,
>(
    mut source: S,
    mut destination: D,
    accept: &TransferAccept,
    cancel: CancellationToken,
    cleanup_timeout: Duration,
) -> Result<TransferComplete, DomainError> {
    let source_minor = FrameRead::protocol_minor(&source);
    let destination_minor = FrameRead::protocol_minor(&destination);
    let initial = queue_tlv::<msg::TransferAccept, _>(&mut source, accept, source_minor);
    let mut source = Some(source);
    let mut source_complete = false;
    let mut warnings = Vec::new();
    let mut failure = initial.err();
    let mut abort_queued = false;
    let mut cleanup_deadline = failure.as_ref().map(|_| Instant::now() + cleanup_timeout);

    loop {
        if cancel.is_cancelled() {
            // The caller no longer awaits a result. Reset both streams now so
            // endpoint owners observe cancellation even during Finish work.
            return Err(unconfirmed(failure.unwrap_or_else(cancelled), None));
        }
        if let Some(error) = &failure {
            // Dropping the source resets it; no producer continues after abort.
            source.take();
            if !abort_queued && !destination.frame_pending() {
                let wire = error.to_wire_facts();
                if let Err(cleanup_error) =
                    queue_tlv::<msg::Error, _>(&mut destination, &wire, destination_minor)
                {
                    return Err(unconfirmed(failure.take().unwrap(), Some(cleanup_error)));
                }
                abort_queued = true;
            }
        }
        let event = tokio::select! {
            _ = cancel.cancelled() => {
                return Err(unconfirmed(failure.unwrap_or_else(cancelled), None));
            }
            _ = async {
                match cleanup_deadline {
                    Some(deadline) => tokio::time::sleep_until(deadline).await,
                    None => std::future::pending().await,
                }
            } => {
                return Err(unconfirmed(
                    failure.take().unwrap(),
                    Some(transfer_failure(
                        RpcErrorCode::RequestTimeout,
                        "destination",
                        "cleanup",
                        "timeout",
                    )),
                ));
            }
            event = next_event(&mut source, &mut destination) => event,
        };
        match event {
            Event::Destination(Ok((MessageKind::Error, body))) => {
                let mut result = decode_wire_error(&body, destination_minor)
                    .unwrap_or_else(|error| unconfirmed(error, None));
                if abort_queued && result.message.is_empty() {
                    if let Some(cause) = failure.filter(|cause| {
                        cause.code == result.code && cause.details == result.details
                    }) {
                        result.message = cause.message;
                    }
                }
                return Err(result);
            }
            Event::Destination(Ok((MessageKind::TransferComplete, body))) => {
                let mut complete: TransferComplete =
                    message_codec::decode::<msg::TransferComplete>(&body, destination_minor)
                        .map_err(|error| {
                            unconfirmed(
                                invalid_transfer_frame(
                                    "invalid_destination_completion",
                                    MessageKind::TransferComplete,
                                    error,
                                ),
                                None,
                            )
                        })?;
                if !source_complete
                    || !matches!(
                        complete.destination_state,
                        DestinationState::Created
                            | DestinationState::Merged
                            | DestinationState::Replaced
                    )
                {
                    return Err(unconfirmed(
                        invalid_transfer_state("unexpected_destination_completion"),
                        None,
                    ));
                }
                // A terminal result fixes the filesystem outcome even if the
                // caller cancelled while the result was travelling back.
                let mut diagnostics = remote_exec_proto::transfer::WarningAccumulator::default();
                diagnostics.extend(complete.warnings);
                diagnostics.extend(warnings);
                complete.warnings = diagnostics.finish();
                if let Err(error) = tokio::io::AsyncWriteExt::shutdown(&mut destination).await {
                    tracing::debug!(%error, "transfer destination FIN failed after its authoritative completion");
                }
                return Ok(complete);
            }
            Event::Destination(Ok((kind, _))) => {
                let error = invalid_transfer_kind("unexpected_transfer_destination_frame", kind);
                return Err(unconfirmed(failure.unwrap_or(error), None));
            }
            Event::Destination(Err(error)) => {
                let error = frame_error("destination", "read", error);
                return Err(match failure {
                    Some(cause) => unconfirmed(cause, Some(error)),
                    None => unconfirmed(error, None),
                });
            }
            Event::DestinationFlushed(Err(error)) => {
                let error = frame_error("destination", "flush", error);
                return Err(match failure {
                    Some(cause) => unconfirmed(cause, Some(error)),
                    None => unconfirmed(error, None),
                });
            }
            Event::DestinationFlushed(Ok(())) | Event::SourceFlushed(Ok(())) => {}
            Event::SourceFlushed(Err(error)) => {
                failure = Some(frame_error("source", "flush", error));
                cleanup_deadline = Some(Instant::now() + cleanup_timeout);
            }
            Event::Source(Err(error)) => {
                failure = Some(frame_error("source", "read", error));
                cleanup_deadline = Some(Instant::now() + cleanup_timeout);
            }
            Event::Source(Ok((kind, body))) => {
                let validated = match kind {
                    MessageKind::RootStart => {
                        transcode::<msg::RootStart>(&body, source_minor, destination_minor)
                    }
                    MessageKind::EntryStart => {
                        transcode::<msg::EntryStart>(&body, source_minor, destination_minor)
                    }
                    MessageKind::EntryEnd => {
                        transcode::<msg::EntryEnd>(&body, source_minor, destination_minor)
                    }
                    MessageKind::RawData => Ok((MessageKind::RawData, body)),
                    MessageKind::TransferComplete => {
                        match message_codec::decode::<msg::TransferComplete>(&body, source_minor) {
                            Ok(complete) => {
                                source_complete = true;
                                warnings = complete.warnings.clone();
                                if let Some(source) = source.as_mut() {
                                    if let Err(error) =
                                        tokio::io::AsyncWriteExt::shutdown(source).await
                                    {
                                        tracing::debug!(%error, "transfer source FIN failed after its terminal output; awaiting destination outcome");
                                    }
                                }
                                source.take();
                                message_codec::encode::<msg::TransferComplete>(
                                    &complete,
                                    destination_minor,
                                )
                                .map(message_codec::EncodedMessage::into_parts)
                                .map_err(|_| {
                                    transfer_failure(
                                        RpcErrorCode::Internal,
                                        "destination",
                                        "encode",
                                        "unsupported_destination_message",
                                    )
                                })
                            }
                            Err(error) => Err(invalid_transfer_frame(
                                "invalid_source_completion",
                                kind,
                                error,
                            )),
                        }
                    }
                    MessageKind::Error => {
                        Err(decode_wire_error(&body, source_minor).unwrap_or_else(|error| error))
                    }
                    other => Err(invalid_transfer_kind(
                        "unexpected_transfer_source_frame",
                        other,
                    )),
                };
                match validated {
                    Err(error) => {
                        failure = Some(error);
                        cleanup_deadline = Some(Instant::now() + cleanup_timeout);
                    }
                    Ok((kind, body)) => {
                        if let Err(error) = destination.enqueue_owned_frame(
                            kind,
                            &mut remote_exec_proto::message_codec::MessageBody::new(body),
                        ) {
                            return Err(unconfirmed(
                                frame_error("destination", "write", error),
                                None,
                            ));
                        }
                    }
                }
            }
        }
    }
}

fn transcode<M: TlvMessage>(
    body: &[u8],
    source_minor: u16,
    destination_minor: u16,
) -> Result<(MessageKind, Vec<u8>), DomainError> {
    let value = message_codec::decode::<M>(body, source_minor).map_err(|error| {
        invalid_transfer_frame("invalid_transfer_source_message", M::KIND, error)
    })?;
    message_codec::encode::<M>(&value, destination_minor)
        .map(message_codec::EncodedMessage::into_parts)
        .map_err(|_| {
            transfer_failure(
                RpcErrorCode::Internal,
                "destination",
                "encode",
                "unsupported_destination_message",
            )
        })
}

fn invalid_transfer_frame(
    reason: &str,
    kind: MessageKind,
    error: remote_exec_proto::id_tlv::value::CodecError,
) -> DomainError {
    tracing::debug!(frame = kind.name(), %error, "invalid transfer source frame");
    DomainError::new(RpcErrorCode::BadRequest, "")
        .with_operation("transfer")
        .with_extension("reason", ExtensionValue::string(reason))
        .with_extension("frame", ExtensionValue::string(kind.name()))
}

fn queue_tlv<M: TlvMessage, W: FrameWrite>(
    writer: &mut W,
    value: &M::Payload,
    minor: u16,
) -> Result<(), DomainError> {
    let message = message_codec::encode::<M>(value, minor).map_err(|_| {
        transfer_failure(
            RpcErrorCode::Internal,
            "outbound",
            "encode",
            "message_encoding_failed",
        )
    })?;
    writer
        .enqueue_encoded(message)
        .map_err(|error| frame_error("outbound", "write", error))
}

fn client_error(error: DaemonClientError, side: &str, phase: &str) -> DomainError {
    match error {
        DaemonClientError::Rpc { error } => error,
        DaemonClientError::RequestTimeout(error) => crate::error_context::attach_native_io(
            transfer_failure(RpcErrorCode::RequestTimeout, side, phase, "timeout"),
            &error,
        ),
        DaemonClientError::Transport(error) => crate::error_context::attach_native_io(
            transfer_failure(RpcErrorCode::DaemonUnavailable, side, phase, "transport"),
            &error,
        ),
        DaemonClientError::ConnectionRejected(error) => crate::error_context::attach_native_io(
            transfer_failure(
                RpcErrorCode::DaemonUnavailable,
                side,
                phase,
                "connection_rejected",
            ),
            &error,
        ),
        DaemonClientError::Decode(error) => crate::error_context::attach_native_io(
            transfer_failure(RpcErrorCode::Internal, side, phase, "invalid_response"),
            &error,
        ),
    }
}

fn frame_error(side: &str, phase: &str, error: FrameError) -> DomainError {
    let (code, reason, io_error) = match error {
        FrameError::Eof => (RpcErrorCode::DaemonUnavailable, "eof", None),
        FrameError::Truncated => (RpcErrorCode::DaemonUnavailable, "truncated", None),
        FrameError::Io(error) => (RpcErrorCode::DaemonUnavailable, "io", Some(error)),
        FrameError::Unusable => (RpcErrorCode::DaemonUnavailable, "unusable", None),
        FrameError::UnexpectedInput => (RpcErrorCode::BadRequest, "unexpected_input", None),
        FrameError::TooLarge => (RpcErrorCode::BadRequest, "frame_too_large", None),
        FrameError::InvalidKind => (RpcErrorCode::BadRequest, "invalid_kind", None),
        FrameError::InvalidVarint => (RpcErrorCode::BadRequest, "invalid_length", None),
        FrameError::UnsupportedMinor { .. } => {
            (RpcErrorCode::BadRequest, "unsupported_message", None)
        }
        FrameError::Encode(_) => (RpcErrorCode::Internal, "frame_encode", None),
        FrameError::WritePending => (RpcErrorCode::Internal, "write_pending", None),
    };
    let mut result = transfer_failure(code, side, phase, reason);
    if let Some(error) = io_error {
        result = remote_exec_proto::system_error::with_io(result, None, &error);
    }
    result
}

fn transfer_failure(code: RpcErrorCode, side: &str, phase: &str, reason: &str) -> DomainError {
    DomainError::new(code, "")
        .with_operation("transfer")
        .with_extension("side", ExtensionValue::string(side))
        .with_extension("phase", ExtensionValue::string(phase))
        .with_extension("reason", ExtensionValue::string(reason))
}

fn invalid_transfer_kind(reason: &str, kind: MessageKind) -> DomainError {
    DomainError::new(RpcErrorCode::BadRequest, "")
        .with_operation("transfer")
        .with_extension("reason", ExtensionValue::string(reason))
        .with_extension("frame", ExtensionValue::string(kind.name()))
}

fn invalid_transfer_state(reason: &str) -> DomainError {
    transfer_failure(RpcErrorCode::BadRequest, "destination", "validate", reason)
}

fn unconfirmed(error: DomainError, cleanup_error: Option<DomainError>) -> DomainError {
    error.with_transfer_unconfirmed(cleanup_error.as_ref())
}

async fn endpoint(
    state: &crate::BrokerState,
    target: &str,
    side: &str,
) -> anyhow::Result<Endpoint> {
    let (link, deadline, cleanup_timeout) =
        state.transfer_endpoint(target).await.map_err(|error| {
            if let Some(domain) = crate::error_context::domain_error(&error) {
                let code = match RpcErrorCode::from_wire_value(domain.code.as_str()) {
                    Some(
                        code @ (RpcErrorCode::RequestTimeout | RpcErrorCode::DaemonUnavailable),
                    ) => code,
                    _ => return error,
                };
                let reason = if code == RpcErrorCode::RequestTimeout {
                    "timeout"
                } else {
                    "unavailable"
                };
                return crate::error_context::attach_native_io(
                    transfer_failure(code, side, "setup", reason),
                    &error,
                )
                .into();
            }
            crate::error_context::attach_native_io(
                transfer_failure(RpcErrorCode::DaemonUnavailable, side, "setup", "transport"),
                &error,
            )
            .into()
        })?;
    if !link
        .cached_info()
        .capabilities
        .supports_compatible_transfer()
    {
        let code = if side == "source" {
            RpcErrorCode::TransferSourceUnsupported
        } else {
            RpcErrorCode::TransferDestinationUnsupported
        };
        return Err(
            transfer_failure(code, side, "setup", "transfer_not_supported")
                .with_target(target)
                .into(),
        );
    }
    Ok(Endpoint {
        link,
        deadline,
        cleanup_timeout,
    })
}

fn source_type(sources: &[TransferEndpoint], roots: &[Root]) -> TransferSourceType {
    if sources.len() > 1 {
        return TransferSourceType::Multiple;
    }
    match roots.first().map(|root| root.kind) {
        Some(RootKind::Directory) => TransferSourceType::Directory,
        _ => TransferSourceType::File,
    }
}

fn transfer_mode(mode: &TransferDestinationMode) -> TransferMode {
    match mode {
        TransferDestinationMode::Auto => TransferMode::Auto,
        TransferDestinationMode::Exact => TransferMode::Exact,
        TransferDestinationMode::IntoDirectory => TransferMode::IntoDirectory,
    }
}

fn invalid_input(message: impl Into<String>) -> DomainError {
    DomainError::new(RpcErrorCode::BadRequest, message)
}

fn cancelled() -> DomainError {
    transfer_failure(
        RpcErrorCode::TransferFailed,
        "broker",
        "relay",
        "caller_cancelled",
    )
}

fn decode_wire_error(body: &[u8], minor: u16) -> Result<DomainError, DomainError> {
    message_codec::decode::<msg::Error>(body, minor)
        .map(|error| remote_exec_proto::transfer::error_from_wire(&error))
        .map_err(|_| {
            DomainError::new(RpcErrorCode::BadRequest, "")
                .with_operation("transfer")
                .with_extension("reason", ExtensionValue::string("invalid_transfer_error"))
        })
}

#[cfg(test)]
mod tests;
