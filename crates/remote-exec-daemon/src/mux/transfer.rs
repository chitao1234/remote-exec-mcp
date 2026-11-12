//! Daemon-side yamux transfer streams.
//!
//! A source daemon serves `ExportOpen`: it reports roots, waits for the
//! destination's `TransferAccept`, then streams entries. A destination daemon
//! serves `ImportOpen`: it resolves placement, returns `TransferAccept`, then
//! writes the incoming entry stream.

use std::sync::Arc;

use remote_exec_host::TransferError;
use remote_exec_host::transfer::stream::{
    ExportEvent, TransferContext, prepare_export, prepare_import, stream_export,
};
use remote_exec_mux::{MuxStream, read_frame, write_error, write_json};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    EntryEnd, EntryStart, ExportOpen, ImportOpen, RootStart, Roots, TransferAccept,
    TransferComplete,
};
use tokio_util::sync::CancellationToken;

use crate::AppState;

pub(crate) async fn serve_export(
    mut stream: MuxStream,
    open: ExportOpen,
    state: Arc<AppState>,
    cancel: CancellationToken,
) {
    let context = TransferContext::from_state(&state);
    let prepared =
        match prepare_export(&context, open.sources, open.symlink_mode, open.exclude).await {
            Ok(prepared) => prepared,
            Err(error) => {
                reject_transfer(&mut stream, error).await;
                return;
            }
        };
    let roots = Roots {
        source_endpoint_id: prepared.source_endpoint_id.clone(),
        roots: prepared.roots.clone(),
        compression: open.compression,
    };
    if write_json(&mut stream, MessageKind::Roots, &roots)
        .await
        .is_err()
    {
        return;
    }

    let accept: TransferAccept = match read_frame(&mut stream).await {
        Ok((MessageKind::TransferAccept, body)) => match serde_json::from_slice(&body) {
            Ok(accept) => accept,
            Err(error) => {
                reject_invalid(&mut stream, &format!("invalid transfer accept: {error}")).await;
                return;
            }
        },
        Ok((MessageKind::Error, body)) => {
            log_remote_error(&body);
            return;
        }
        Ok((kind, _)) => {
            reject_invalid(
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

    let mut events = stream_export(prepared, accept.root_plan.clone(), accept.compression);
    loop {
        let event = tokio::select! {
            _ = cancel.cancelled() => break,
            event = events.recv() => event,
        };
        let Some(event) = event else {
            let error = TransferError::internal("transfer export stream ended unexpectedly");
            reject_transfer(&mut stream, error).await;
            return;
        };
        match event {
            Ok(ExportEvent::RootStart { root_index, name }) => {
                let frame = RootStart { root_index, name };
                if write_json(&mut stream, MessageKind::RootStart, &frame)
                    .await
                    .is_err()
                {
                    return;
                }
            }
            Ok(ExportEvent::EntryStart(entry)) => {
                if write_json(&mut stream, MessageKind::EntryStart, &entry)
                    .await
                    .is_err()
                {
                    return;
                }
            }
            Ok(ExportEvent::Data(bytes)) => {
                if remote_exec_mux::write_frame(&mut stream, MessageKind::RawData, &bytes)
                    .await
                    .is_err()
                {
                    return;
                }
            }
            Ok(ExportEvent::EntryEnd) => {
                if write_json(&mut stream, MessageKind::EntryEnd, &EntryEnd {})
                    .await
                    .is_err()
                {
                    return;
                }
            }
            Ok(ExportEvent::Complete {
                entries,
                bytes,
                warnings,
            }) => {
                let complete = TransferComplete {
                    entries,
                    files: 0,
                    directories: 0,
                    bytes,
                    destination_state: remote_exec_proto::wire_contract::DestinationState::Merged,
                    committed_roots: Vec::new(),
                    warnings,
                };
                let _ = write_json(&mut stream, MessageKind::TransferComplete, &complete).await;
                let _ = tokio::io::AsyncWriteExt::shutdown(&mut stream).await;
                return;
            }
            Err(error) => {
                reject_transfer(&mut stream, error).await;
                return;
            }
        }
    }
}

pub(crate) async fn serve_import(
    mut stream: MuxStream,
    open: ImportOpen,
    state: Arc<AppState>,
    cancel: CancellationToken,
) {
    let context = TransferContext::from_state(&state);
    let (accept, writer) = match prepare_import(&context, open).await {
        Ok(prepared) => prepared,
        Err(error) => {
            reject_transfer(&mut stream, error).await;
            return;
        }
    };
    if write_json(&mut stream, MessageKind::TransferAccept, &accept)
        .await
        .is_err()
    {
        return;
    }

    loop {
        let frame = tokio::select! {
            _ = cancel.cancelled() => break,
            frame = read_frame(&mut stream) => frame,
        };
        let Ok((kind, body)) = frame else {
            break;
        };
        let result = match kind {
            MessageKind::RootStart => match serde_json::from_slice::<RootStart>(&body) {
                Ok(frame) => writer.begin_root(frame.root_index, frame.name).await,
                Err(error) => {
                    reject_invalid(&mut stream, &format!("invalid root start: {error}")).await;
                    return;
                }
            },
            MessageKind::EntryStart => match serde_json::from_slice::<EntryStart>(&body) {
                Ok(frame) => writer.begin_entry(frame).await,
                Err(error) => {
                    reject_invalid(&mut stream, &format!("invalid entry start: {error}")).await;
                    return;
                }
            },
            MessageKind::RawData => writer.write_data(body).await,
            MessageKind::EntryEnd => writer.end_entry().await,
            MessageKind::TransferComplete => {
                match writer.finish().await {
                    Ok(summary) => {
                        let _ =
                            write_json(&mut stream, MessageKind::TransferComplete, &summary).await;
                    }
                    Err(error) => {
                        send_partial(&mut stream, &writer, error).await;
                    }
                }
                let _ = tokio::io::AsyncWriteExt::shutdown(&mut stream).await;
                return;
            }
            MessageKind::Error => {
                log_remote_error(&body);
                let error = TransferError::failed("transfer aborted by the broker");
                send_partial(&mut stream, &writer, error).await;
                let _ = tokio::io::AsyncWriteExt::shutdown(&mut stream).await;
                return;
            }
            other => {
                reject_invalid(
                    &mut stream,
                    &format!("unexpected transfer frame {}", other.name()),
                )
                .await;
                return;
            }
        };
        if let Err(error) = result {
            send_partial(&mut stream, &writer, error).await;
            let _ = tokio::io::AsyncWriteExt::shutdown(&mut stream).await;
            return;
        }
    }
}

async fn send_partial(
    stream: &mut MuxStream,
    writer: &remote_exec_host::transfer::stream::ImportWriter,
    error: TransferError,
) {
    match writer.abort().await {
        Ok(summary) => {
            let _ = write_json(stream, MessageKind::TransferComplete, &summary).await;
        }
        Err(_) => reject_transfer(stream, error).await,
    }
}

async fn reject_transfer(stream: &mut MuxStream, error: TransferError) {
    let error: DomainError = error.into();
    let _ = write_error(stream, &error).await;
    let _ = tokio::io::AsyncWriteExt::shutdown(stream).await;
}

async fn reject_invalid(stream: &mut MuxStream, message: &str) {
    let error = DomainError::new(RpcErrorCode::BadRequest, message);
    let _ = write_error(stream, &error).await;
    let _ = tokio::io::AsyncWriteExt::shutdown(stream).await;
}

fn log_remote_error(body: &[u8]) {
    if let Ok(error) = serde_json::from_slice::<remote_exec_proto::wire_contract::Error>(body) {
        let error = remote_exec_mux::wire_to_domain(&error);
        tracing::debug!(code = %error.code.as_str(), message = %error.message, "peer reported a transfer error");
    }
}
