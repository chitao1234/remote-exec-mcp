//! Transfer orchestration over yamux streams.
//!
//! The broker only routes frames. The source reports roots, the destination
//! resolves placement and returns an accept, and entries flow source to
//! destination until completion.

use std::path::Path;
use std::sync::Arc;

use bytes::Bytes;
use remote_exec_host::transfer::stream::{
    ExportEvent, ImportWriter, TransferContext, prepare_export, prepare_import, stream_export,
};
use remote_exec_mux::{MuxStream, read_frame, write_error, write_frame, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::public::{TransferDestinationMode, TransferEndpoint};
use remote_exec_proto::rpc::{RpcErrorCode, TransferImportResponse};
use remote_exec_proto::transfer::{TransferCompression, TransferSourceType};
use remote_exec_proto::wire_contract::{
    DestinationState, EntryEnd, EntryStart, ExportOpen, ImportOpen, Root, RootKind, RootStart,
    Roots, TransferComplete, TransferMode, TransferWarning as WireTransferWarning,
};
use tokio::sync::mpsc;

use crate::daemon_link::DaemonLink;
use crate::local::BrokerHostOrTarget;

use super::TransferPlanRequest;

pub(super) struct StreamTransferOutcome {
    pub(super) source_type: TransferSourceType,
    pub(super) summary: TransferImportResponse,
    pub(super) resolved_destination: TransferEndpoint,
}

enum Endpoint {
    Local,
    Remote(Arc<DaemonLink>),
}

enum SourceSession {
    Remote(MuxStream),
    Local(mpsc::Receiver<Result<ExportEvent, remote_exec_host::TransferError>>),
}

enum DestinationSink {
    Remote(MuxStream),
    Local(ImportWriter),
}

enum SourceFrame {
    RootStart(RootStart),
    EntryStart(EntryStart),
    Data(Bytes),
    EntryEnd,
    Complete(Vec<WireTransferWarning>),
}

/// Run the yamux transfer path.
pub(super) async fn execute_stream_transfer(
    state: &crate::BrokerState,
    request: &TransferPlanRequest,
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
        return Err(invalid_input(
            "all transfer sources must name the same target",
        ));
    }
    let destination_target = request.requested_destination.target.as_str();
    if source_target == destination_target
        && request
            .sources
            .iter()
            .any(|source| source.path == request.requested_destination.path)
    {
        return Err(invalid_input("source and destination must differ"));
    }

    let source_endpoint = endpoint(state, source_target).await?;
    let destination_endpoint = endpoint(state, destination_target).await?;
    let compression = if state.enable_transfer_compression
        && source_endpoint.supports_compression()
        && destination_endpoint.supports_compression()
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

    let prepared_source = match &source_endpoint {
        Endpoint::Remote(link) => {
            let (stream, roots) = link.open_transfer_export(&export_open).await?;
            OpenedSource::Remote { stream, roots }
        }
        Endpoint::Local => {
            let context = local_context(state);
            let prepared = prepare_export(
                &context,
                export_open.sources.clone(),
                export_open.symlink_mode,
                export_open.exclude.clone(),
            )
            .await?;
            let roots = Roots {
                source_endpoint_id: prepared.source_endpoint_id.clone(),
                roots: prepared.roots.clone(),
                compression: export_open.compression,
            };
            OpenedSource::Local {
                prepared: Box::new(prepared),
                roots,
            }
        }
    };

    let roots = prepared_source.roots().clone();
    let import_open = ImportOpen {
        transfer_id: export_open.transfer_id.clone(),
        destination: request.requested_destination.path.clone(),
        mode: transfer_mode(&request.destination_mode),
        overwrite: request.overwrite,
        create_parent: request.create_parent,
        roots: roots.roots.clone(),
        source_endpoint_id: roots.source_endpoint_id.clone(),
        compression: roots.compression,
    };

    let (accept, mut sink) = match &destination_endpoint {
        Endpoint::Remote(link) => {
            let (stream, accept) = link.open_transfer_import(&import_open).await?;
            (accept, DestinationSink::Remote(stream))
        }
        Endpoint::Local => {
            let context = local_context(state);
            let (accept, writer) = prepare_import(&context, import_open).await?;
            (accept, DestinationSink::Local(writer))
        }
    };

    let mut source = match prepared_source {
        OpenedSource::Remote { mut stream, .. } => {
            write_json(&mut stream, MessageKind::TransferAccept, &accept).await?;
            SourceSession::Remote(stream)
        }
        OpenedSource::Local { prepared, .. } => {
            let events = stream_export(*prepared, accept.root_plan.clone(), accept.compression);
            SourceSession::Local(events)
        }
    };

    let mut warnings = Vec::new();
    let mut failure = None;
    loop {
        match source.next().await {
            Ok(Some(frame)) => match frame {
                SourceFrame::RootStart(frame) => {
                    if let Err(error) = sink.begin_root(frame).await {
                        failure = Some(error);
                        break;
                    }
                }
                SourceFrame::EntryStart(frame) => {
                    if let Err(error) = sink.begin_entry(frame).await {
                        failure = Some(error);
                        break;
                    }
                }
                SourceFrame::Data(bytes) => {
                    if let Err(error) = sink.data(bytes).await {
                        failure = Some(error);
                        break;
                    }
                }
                SourceFrame::EntryEnd => {
                    if let Err(error) = sink.end_entry().await {
                        failure = Some(error);
                        break;
                    }
                }
                SourceFrame::Complete(source_warnings) => {
                    warnings = source_warnings;
                    break;
                }
            },
            Ok(None) => break,
            Err(error) => {
                failure = Some(error);
                break;
            }
        }
    }

    if let Some(error) = failure {
        let partial = sink.abort().await.ok();
        return Err(partial_error(error, partial));
    }

    let complete = match sink.finish().await {
        Ok(complete) if complete.destination_state != DestinationState::Partial => complete,
        Ok(complete) => {
            return Err(partial_error(
                anyhow::anyhow!("transfer destination reported a partial result"),
                Some(complete),
            ));
        }
        Err(error) => {
            let partial = sink.abort().await.ok();
            return Err(partial_error(error, partial));
        }
    };
    let source_type = source_type(&request.sources, &roots.roots);
    let summary = TransferImportResponse {
        source_type,
        bytes_copied: complete.bytes,
        files_copied: complete.files,
        directories_copied: complete.directories,
        replaced: complete.destination_state == DestinationState::Replaced,
        warnings: warnings
            .into_iter()
            .map(|warning| {
                remote_exec_proto::rpc::TransferWarning::from_raw_code(
                    warning.code,
                    warning.message,
                )
            })
            .collect(),
    };
    let resolved_destination = TransferEndpoint {
        target: request.requested_destination.target.clone(),
        path: accept.resolved_destination,
    };
    Ok(StreamTransferOutcome {
        source_type,
        summary,
        resolved_destination,
    })
}

enum OpenedSource {
    Remote {
        stream: MuxStream,
        roots: Roots,
    },
    Local {
        prepared: Box<remote_exec_host::transfer::stream::PreparedExport>,
        roots: Roots,
    },
}

impl Endpoint {
    fn supports_compression(&self) -> bool {
        match self {
            Self::Local => true,
            Self::Remote(link) => link.supports_transfer_compression(),
        }
    }
}

impl OpenedSource {
    fn roots(&self) -> &Roots {
        match self {
            Self::Remote { roots, .. } | Self::Local { roots, .. } => roots,
        }
    }
}

impl SourceSession {
    async fn next(&mut self) -> anyhow::Result<Option<SourceFrame>> {
        match self {
            Self::Remote(stream) => {
                let (kind, body) = read_frame(stream).await?;
                match kind {
                    MessageKind::RootStart => {
                        Ok(Some(SourceFrame::RootStart(serde_json::from_slice(&body)?)))
                    }
                    MessageKind::EntryStart => Ok(Some(SourceFrame::EntryStart(
                        serde_json::from_slice(&body)?,
                    ))),
                    MessageKind::RawData => Ok(Some(SourceFrame::Data(Bytes::from(body)))),
                    MessageKind::EntryEnd => Ok(Some(SourceFrame::EntryEnd)),
                    MessageKind::TransferComplete => {
                        let complete: TransferComplete = serde_json::from_slice(&body)?;
                        Ok(Some(SourceFrame::Complete(complete.warnings)))
                    }
                    MessageKind::Error => Err(decode_wire_error(&body)),
                    other => Err(anyhow::anyhow!(
                        "unexpected transfer source frame {}",
                        other.name()
                    )),
                }
            }
            Self::Local(receiver) => match receiver.recv().await {
                Some(Ok(event)) => Ok(Some(match event {
                    ExportEvent::RootStart { root_index, name } => {
                        SourceFrame::RootStart(RootStart { root_index, name })
                    }
                    ExportEvent::EntryStart(entry) => SourceFrame::EntryStart(entry),
                    ExportEvent::Data(bytes) => SourceFrame::Data(bytes),
                    ExportEvent::EntryEnd => SourceFrame::EntryEnd,
                    ExportEvent::Complete { warnings, .. } => SourceFrame::Complete(warnings),
                })),
                Some(Err(error)) => Err(error.into()),
                None => Err(anyhow::anyhow!(
                    "transfer source stream ended without completion"
                )),
            },
        }
    }
}

impl DestinationSink {
    async fn begin_root(&mut self, frame: RootStart) -> anyhow::Result<()> {
        match self {
            Self::Remote(stream) => {
                write_json(stream, MessageKind::RootStart, &frame).await?;
            }
            Self::Local(writer) => {
                writer.begin_root(frame.root_index, frame.name).await?;
            }
        }
        Ok(())
    }

    async fn begin_entry(&mut self, frame: EntryStart) -> anyhow::Result<()> {
        match self {
            Self::Remote(stream) => {
                write_json(stream, MessageKind::EntryStart, &frame).await?;
            }
            Self::Local(writer) => {
                writer.begin_entry(frame).await?;
            }
        }
        Ok(())
    }

    async fn data(&mut self, bytes: Bytes) -> anyhow::Result<()> {
        match self {
            Self::Remote(stream) => {
                write_frame(stream, MessageKind::RawData, &bytes).await?;
            }
            Self::Local(writer) => {
                writer.write_data(bytes.to_vec()).await?;
            }
        }
        Ok(())
    }

    async fn end_entry(&mut self) -> anyhow::Result<()> {
        match self {
            Self::Remote(stream) => {
                write_json(stream, MessageKind::EntryEnd, &EntryEnd {}).await?;
            }
            Self::Local(writer) => {
                writer.end_entry().await?;
            }
        }
        Ok(())
    }

    async fn abort(&mut self) -> anyhow::Result<TransferComplete> {
        match self {
            Self::Remote(stream) => {
                let error = remote_exec_proto::error::Error::new(
                    RpcErrorCode::TransferFailed,
                    "transfer aborted by the broker",
                );
                write_error(stream, &error).await?;
                let (kind, body) = read_frame(stream).await?;
                match kind {
                    MessageKind::TransferComplete => Ok(serde_json::from_slice(&body)?),
                    MessageKind::Error => Err(decode_wire_error(&body)),
                    other => Err(anyhow::anyhow!(
                        "unexpected transfer destination frame {}",
                        other.name()
                    )),
                }
            }
            Self::Local(writer) => Ok(writer.abort().await?),
        }
    }

    async fn finish(&mut self) -> anyhow::Result<TransferComplete> {
        match self {
            Self::Remote(stream) => {
                let marker = TransferComplete {
                    entries: 0,
                    files: 0,
                    directories: 0,
                    bytes: 0,
                    destination_state: DestinationState::Merged,
                    committed_roots: Vec::new(),
                    warnings: Vec::new(),
                };
                write_json(stream, MessageKind::TransferComplete, &marker).await?;
                let (kind, body) = read_frame(stream).await?;
                match kind {
                    MessageKind::TransferComplete => Ok(serde_json::from_slice(&body)?),
                    MessageKind::Error => Err(decode_wire_error(&body)),
                    other => Err(anyhow::anyhow!(
                        "unexpected transfer destination frame {}",
                        other.name()
                    )),
                }
            }
            Self::Local(writer) => Ok(writer.finish().await?),
        }
    }
}

fn partial_error(error: anyhow::Error, partial: Option<TransferComplete>) -> anyhow::Error {
    let mut domain = match error.downcast::<remote_exec_proto::error::Error>() {
        Ok(domain) => domain,
        Err(error) => {
            remote_exec_proto::error::Error::new(RpcErrorCode::TransferFailed, format!("{error:#}"))
        }
    };
    if let Some(complete) = partial {
        domain.details = serde_json::json!({
            "destination_state": destination_state_name(complete.destination_state),
            "committed_paths": complete.committed_roots,
            "bytes_copied": complete.bytes,
            "files_copied": complete.files,
            "directories_copied": complete.directories,
        });
    }
    domain.into()
}

fn destination_state_name(state: DestinationState) -> &'static str {
    match state {
        DestinationState::Created => "created",
        DestinationState::Merged => "merged",
        DestinationState::Replaced => "replaced",
        DestinationState::Partial => "partial",
    }
}

async fn endpoint(state: &crate::BrokerState, target: &str) -> anyhow::Result<Endpoint> {
    match BrokerHostOrTarget::from_name(target) {
        BrokerHostOrTarget::BrokerHost if !state.local_is_remote() => Ok(Endpoint::Local),
        BrokerHostOrTarget::BrokerHost | BrokerHostOrTarget::Target(_) => {
            let handle = state.transfer_remote_target(target).await?;
            let Some(link) = handle.daemon_link() else {
                return Err(unsupported(
                    "target does not expose a mux connection for transfer",
                ));
            };
            if !link.supports_transfer() {
                return Err(unsupported("target does not support streamed transfer"));
            }
            Ok(Endpoint::Remote(link))
        }
    }
}

fn unsupported(message: &str) -> anyhow::Error {
    remote_exec_proto::error::Error::new(RpcErrorCode::UnknownEndpoint, message).into()
}

fn local_context(state: &crate::BrokerState) -> TransferContext {
    TransferContext {
        daemon_id: crate::local::TARGET_NAME.to_string(),
        daemon_instance_id: format!("embedded-{}", uuid::Uuid::new_v4()),
        windows_posix_root: state
            .host_filesystem
            .windows_posix_root()
            .map(Path::to_path_buf),
        sandbox: state.host_sandbox.clone(),
        limits: state.transfer_limits,
        supports_compression: state.enable_transfer_compression,
    }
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

fn invalid_input(message: &str) -> anyhow::Error {
    remote_exec_proto::error::Error::new(RpcErrorCode::BadRequest, message).into()
}

fn decode_wire_error(body: &[u8]) -> anyhow::Error {
    match serde_json::from_slice::<remote_exec_proto::wire_contract::Error>(body) {
        Ok(error) => remote_exec_mux::wire_to_domain(&error).into(),
        Err(error) => error.into(),
    }
}
