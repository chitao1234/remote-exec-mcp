//! Streaming export for the yamux transfer protocol.
//!
//! The source exposes only root metadata up front. Entry bytes are streamed
//! after the destination accepts the transfer.

use std::collections::HashSet;
use std::path::{Path, PathBuf};

use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::rpc::{RpcErrorCode, WarningCode};
use remote_exec_proto::transfer::{
    TRANSFER_CHUNK_BYTES, TransferCompression, TransferLimits, TransferSymlinkMode,
};
use remote_exec_proto::wire_contract::{EntryKind, EntryStart, Root, RootKind, TransferWarning};
use tokio::sync::mpsc;
use tokio_util::sync::CancellationToken;

use crate::{
    error::TransferError,
    path_authority::{PathAuthority, PathAuthorizationCache},
    sandbox::{CompiledFilesystemSandbox, SandboxAccess, authorize_path},
};

use super::TransferContext;

use crate::transfer::exclude::{ExcludeMatcher, normalize_relative_path};
use crate::transfer::path::{host_path, source_path_text};
use crate::transfer::transfer_error_from_sandbox_error;

const EXPORT_CHUNK_BYTES: usize = TRANSFER_CHUNK_BYTES;
const EXPORT_CHANNEL_DEPTH: usize = 8;

pub struct PreparedExportRoot {
    pub path: PathBuf,
    pub name: String,
    pub kind: RootKind,
}

pub struct PreparedExport {
    pub source_endpoint_id: String,
    pub roots: Vec<Root>,
    pub prepared: Vec<PreparedExportRoot>,
    pub symlink_mode: TransferSymlinkMode,
    pub(crate) exclude: ExcludeMatcher,
    pub(crate) limits: TransferLimits,
    pub(crate) sandbox: Option<CompiledFilesystemSandbox>,
}

pub enum ExportEvent {
    RootStart {
        root_index: u32,
        name: String,
    },
    EntryStart(EntryStart),
    Data(Vec<u8>),
    EntryEnd,
    Complete {
        entries: u64,
        bytes: u64,
        warnings: Vec<TransferWarning>,
    },
}

pub async fn prepare_export(
    context: &TransferContext,
    sources: Vec<String>,
    symlink_mode: TransferSymlinkMode,
    exclude: Vec<String>,
) -> Result<PreparedExport, TransferError> {
    let context = context.clone();
    let stop = CancellationToken::new();
    let _cancel_on_drop = stop.clone().drop_guard();
    let worker = tokio::task::spawn_blocking(move || {
        prepare_export_sync(&context, sources, symlink_mode, exclude, &stop)
    });
    let (ready, receiver) = tokio::sync::oneshot::channel();
    tokio::spawn(async move {
        let result = worker.await.unwrap_or_else(|error| {
            Err(TransferError::internal(format!(
                "transfer export prepare failed: {error}"
            )))
        });
        let _ = ready.send(result);
    });
    receiver
        .await
        .map_err(|_| TransferError::internal("transfer export prepare stopped"))?
}

fn prepare_export_sync(
    context: &TransferContext,
    sources: Vec<String>,
    symlink_mode: TransferSymlinkMode,
    exclude: Vec<String>,
    stop: &CancellationToken,
) -> Result<PreparedExport, TransferError> {
    if sources.len() as u64 > context.limits.max_entries {
        return Err(TransferError::limit("max_entries"));
    }
    let mut prepared = Vec::with_capacity(sources.len());
    let mut roots = Vec::with_capacity(sources.len());
    for source in &sources {
        if stop.is_cancelled() {
            return Err(TransferError::failed("transfer export cancelled"));
        }
        let resolved = host_path(source, context.windows_posix_root.as_deref())
            .map_err(|err| TransferError::internal(err.to_string()))?;
        authorize_path(
            context.sandbox.as_ref(),
            SandboxAccess::Read,
            resolved.path(),
        )
        .map_err(|err| transfer_error_from_sandbox_error("transfer source path", source, err))?;
        let path = resolved.into_path_buf();
        let metadata =
            std::fs::symlink_metadata(&path).map_err(|err| map_source_error(&path, err))?;
        let kind = root_kind(&path, &metadata, &symlink_mode)?;
        let name = root_name(&path)?;
        check_path_budget(&name, context.limits.max_path_bytes)?;
        roots.push(Root {
            name: name.clone(),
            kind,
            source_path: Some(
                source_path_text(
                    &super::destination_path::root_location(&path, kind != RootKind::Symlink)
                        .map_err(|error| map_source_error(&path, error))?,
                )?
                .to_owned(),
            ),
        });
        prepared.push(PreparedExportRoot { path, name, kind });
    }

    if stop.is_cancelled() {
        return Err(TransferError::failed("transfer export cancelled"));
    }
    Ok(PreparedExport {
        source_endpoint_id: format!("{}/{}", context.daemon_id, context.daemon_instance_id),
        roots,
        prepared,
        symlink_mode,
        exclude: ExcludeMatcher::compile(&exclude)
            .map_err(|err| TransferError::failed(err.to_string()))?,
        limits: context.limits,
        sandbox: context.sandbox.clone(),
    })
}

/// The receiver owns cancellation; a supervisor retains the blocking producer
/// until its current filesystem call returns and all handles have closed.
pub struct ExportStream {
    receiver: mpsc::Receiver<Result<ExportEvent, TransferError>>,
    closed: CancellationToken,
}

impl ExportStream {
    pub async fn recv(&mut self) -> Option<Result<ExportEvent, TransferError>> {
        self.receiver.recv().await
    }
    pub fn poll_recv(
        &mut self,
        cx: &mut std::task::Context<'_>,
    ) -> std::task::Poll<Option<Result<ExportEvent, TransferError>>> {
        self.receiver.poll_recv(cx)
    }
    pub async fn stop(&mut self) {
        self.receiver.close();
        self.closed.cancelled().await;
    }
}

pub fn stream_export(
    export: PreparedExport,
    root_plan: Vec<String>,
    compression: TransferCompression,
) -> ExportStream {
    let (sender, receiver) = mpsc::channel(EXPORT_CHANNEL_DEPTH);
    let completion = sender.clone();
    let closed = CancellationToken::new();
    let worker_closed = closed.clone();
    let worker = tokio::task::spawn_blocking(move || {
        let mut counters = Counters {
            entries: 0,
            bytes: 0,
            limits: export.limits,
            warnings: remote_exec_proto::transfer::WarningAccumulator::default(),
        };
        let authority = PathAuthority::for_sandbox(export.sandbox.as_ref());
        let mut auth_cache = PathAuthorizationCache::default();
        let result = stream_prepared(
            &export,
            &authority,
            &mut auth_cache,
            &root_plan,
            &compression,
            &sender,
            &mut counters,
        );
        match result {
            Ok(()) => Ok(ExportEvent::Complete {
                entries: counters.entries,
                bytes: counters.bytes,
                warnings: std::mem::take(&mut counters.warnings).finish(),
            }),
            Err(err) => Err(err),
        }
    });
    supervise_export(worker, completion, worker_closed);
    ExportStream { receiver, closed }
}

fn supervise_export(
    worker: tokio::task::JoinHandle<Result<ExportEvent, TransferError>>,
    sender: mpsc::Sender<Result<ExportEvent, TransferError>>,
    closed: CancellationToken,
) {
    tokio::spawn(async move {
        let result = worker.await.unwrap_or_else(|error| {
            Err(TransferError::internal(format!(
                "transfer export worker failed: {error}"
            )))
        });
        // The supervisor owns the one terminal message, including worker panic.
        // A dropped receiver is cancellation; all physical producer work has
        // already finished before its closure receipt is published.
        let _ = sender.send(result).await;
        closed.cancel();
    });
}

fn stream_prepared(
    export: &PreparedExport,
    authority: &PathAuthority<'_>,
    auth_cache: &mut PathAuthorizationCache,
    root_plan: &[String],
    compression: &TransferCompression,
    sender: &mpsc::Sender<Result<ExportEvent, TransferError>>,
    counters: &mut Counters,
) -> Result<(), TransferError> {
    if root_plan.len() != export.prepared.len() {
        return Err(
            TransferError::internal("destination root plan does not match source roots").with_fact(
                "reason",
                ExtensionValue::string("transfer_root_plan_mismatch"),
            ),
        );
    }
    let mut compressor = match compression {
        TransferCompression::None => None,
        TransferCompression::Zstd => Some(zstd::bulk::Compressor::new(3).map_err(|error| {
            TransferError::internal(format!(
                "unable to initialize transfer compression: {error}"
            ))
        })?),
    };
    for (index, root) in export.prepared.iter().enumerate() {
        send(
            sender,
            ExportEvent::RootStart {
                root_index: index as u32,
                name: root_plan[index].clone(),
            },
        )?;
        let mut visited = HashSet::new();
        stream_entry(
            export,
            authority,
            auth_cache,
            &root.path,
            index as u32,
            &root.path,
            Path::new(""),
            &mut compressor,
            sender,
            counters,
            &mut visited,
        )?;
    }
    Ok(())
}

#[allow(clippy::too_many_arguments)]
fn stream_entry(
    export: &PreparedExport,
    authority: &PathAuthority<'_>,
    auth_cache: &mut PathAuthorizationCache,
    root_path: &Path,
    root_index: u32,
    current_path: &Path,
    rel_path: &Path,
    compressor: &mut Option<zstd::bulk::Compressor<'static>>,
    sender: &mpsc::Sender<Result<ExportEvent, TransferError>>,
    counters: &mut Counters,
    visited: &mut HashSet<PathBuf>,
) -> Result<(), TransferError> {
    check_receiver(sender)?;
    let metadata = std::fs::symlink_metadata(current_path)
        .map_err(|err| map_source_error(current_path, err))?;
    let rel_text = normalize_relative_path(rel_path)?;
    if !rel_path.as_os_str().is_empty() && export.exclude.is_excluded_path(&rel_text) {
        return Ok(());
    }
    authorize_export_path(
        authority,
        auth_cache,
        current_path,
        Some(metadata.file_type().is_symlink()),
    )?;
    if metadata.file_type().is_symlink() {
        match export.symlink_mode {
            TransferSymlinkMode::Skip => {
                counters
                    .warnings
                    .push(skipped_symlink_warning(root_path, current_path));
                return Ok(());
            }
            TransferSymlinkMode::Follow => {
                let target = std::fs::metadata(current_path)
                    .map_err(|err| map_source_error(current_path, err))?;
                if target.is_dir() {
                    let ancestor = mark_visited(current_path, visited)?;
                    send_entry_dir(sender, root_index, &rel_text, &target, counters)?;
                    stream_directory(
                        export,
                        authority,
                        auth_cache,
                        root_path,
                        root_index,
                        current_path,
                        compressor,
                        sender,
                        counters,
                        visited,
                    )?;
                    visited.remove(&ancestor);
                } else if target.is_file() {
                    send_file(
                        current_path,
                        root_index,
                        &rel_text,
                        &target,
                        compressor,
                        sender,
                        counters,
                    )?;
                } else {
                    counters
                        .warnings
                        .push(skipped_unsupported_warning(root_path, current_path));
                    return Ok(());
                }
                return Ok(());
            }
            TransferSymlinkMode::Preserve => {
                let target = std::fs::read_link(current_path)
                    .map_err(|err| map_source_error(current_path, err))?;
                let entry = EntryStart {
                    root_index,
                    rel_path: rel_text,
                    kind: EntryKind::Symlink,
                    size: 0,
                    mode: mode_bits(&metadata),
                    symlink_target: Some(source_path_text(&target)?.to_owned()),
                };
                counters.start_entry(&entry)?;
                send(sender, ExportEvent::EntryStart(entry))?;
                send(sender, ExportEvent::EntryEnd)?;
                return Ok(());
            }
        }
    }

    if metadata.is_dir() {
        let ancestor = mark_visited(current_path, visited)?;
        send_entry_dir(sender, root_index, &rel_text, &metadata, counters)?;
        stream_directory(
            export,
            authority,
            auth_cache,
            root_path,
            root_index,
            current_path,
            compressor,
            sender,
            counters,
            visited,
        )?;
        visited.remove(&ancestor);
        return Ok(());
    }
    if metadata.is_file() {
        send_file(
            current_path,
            root_index,
            &rel_text,
            &metadata,
            compressor,
            sender,
            counters,
        )?;
        return Ok(());
    }
    counters
        .warnings
        .push(skipped_unsupported_warning(root_path, current_path));
    Ok(())
}

fn authorize_export_path(
    authority: &PathAuthority<'_>,
    cache: &mut PathAuthorizationCache,
    path: &Path,
    leaf_is_symlink: Option<bool>,
) -> Result<(), TransferError> {
    authority
        .authorize_cached(cache, path, SandboxAccess::Read, leaf_is_symlink)
        .map_err(|err| {
            transfer_error_from_sandbox_error(
                "transfer source path",
                &crate::host_path::display_path(path),
                err,
            )
        })
}

#[allow(clippy::too_many_arguments)]
fn stream_directory(
    export: &PreparedExport,
    authority: &PathAuthority<'_>,
    auth_cache: &mut PathAuthorizationCache,
    root_path: &Path,
    root_index: u32,
    directory_path: &Path,
    compressor: &mut Option<zstd::bulk::Compressor<'static>>,
    sender: &mpsc::Sender<Result<ExportEvent, TransferError>>,
    counters: &mut Counters,
    visited: &mut HashSet<PathBuf>,
) -> Result<(), TransferError> {
    let entries =
        std::fs::read_dir(directory_path).map_err(|err| map_source_error(directory_path, err))?;
    for entry in entries {
        check_receiver(sender)?;
        let entry = entry.map_err(|err| map_source_error(directory_path, err))?;
        let path = entry.path();
        let child_rel = path
            .strip_prefix(root_path)
            .map_err(|_| TransferError::internal("source path escaped its root"))?;
        let rel_text = normalize_relative_path(child_rel)?;
        let metadata =
            std::fs::symlink_metadata(&path).map_err(|err| map_source_error(&path, err))?;
        if metadata.is_dir() {
            if export.exclude.is_excluded_directory(&rel_text) {
                continue;
            }
        } else if export.exclude.is_excluded_path(&rel_text) {
            continue;
        }
        stream_entry(
            export, authority, auth_cache, root_path, root_index, &path, child_rel, compressor,
            sender, counters, visited,
        )?;
    }
    Ok(())
}

#[allow(clippy::too_many_arguments)]
fn send_file(
    path: &Path,
    root_index: u32,
    rel_text: &str,
    metadata: &std::fs::Metadata,
    compressor: &mut Option<zstd::bulk::Compressor<'static>>,
    sender: &mpsc::Sender<Result<ExportEvent, TransferError>>,
    counters: &mut Counters,
) -> Result<(), TransferError> {
    let size = metadata.len();
    let entry = EntryStart {
        root_index,
        rel_path: rel_text.to_string(),
        kind: EntryKind::File,
        size,
        mode: mode_bits(metadata),
        symlink_target: None,
    };
    counters.start_entry(&entry)?;
    send(sender, ExportEvent::EntryStart(entry))?;

    let mut file = std::fs::File::open(path).map_err(|err| map_source_error(path, err))?;
    let mut buffer = Vec::new();
    let mut entry_bytes = 0u64;
    loop {
        // Reserve the existing queue slot before reading or compressing. A
        // blocked consumer therefore owns the only produced in-flight batch.
        let permit = tokio::runtime::Handle::current()
            .block_on(sender.reserve())
            .map_err(|_| TransferError::failed("transfer export cancelled"))?;
        // Use the initial size as a chunk-sizing hint. After that point, read
        // one ordinary byte and continue in full chunks if the file grew.
        let remaining_hint = size.saturating_sub(entry_bytes);
        let wanted = if remaining_hint > 0 {
            remaining_hint.min(EXPORT_CHUNK_BYTES as u64) as usize
        } else if entry_bytes == size {
            1
        } else {
            EXPORT_CHUNK_BYTES
        };
        let read = if compressor.is_some() {
            // Compression retains and reuses this initialized scratch.
            buffer.resize(wanted, 0);
            std::io::Read::read(&mut file, &mut buffer)
                .map_err(|err| map_source_error(path, err))?
        } else {
            // File/Take's read_to_end appends initialized bytes into spare
            // capacity. This allocation moves to the consumer, so zeroing the
            // next owned chunk before the file overwrites it serves no purpose.
            buffer.reserve(wanted);
            std::io::Read::read_to_end(
                &mut std::io::Read::take(&mut file, wanted as u64),
                &mut buffer,
            )
            .map_err(|err| map_source_error(path, err))?
        };
        if read == 0 {
            break;
        }
        let next_entry_bytes = entry_bytes
            .checked_add(read as u64)
            .ok_or_else(|| TransferError::limit_exceeded("entry byte count overflow"))?;
        if next_entry_bytes > counters.limits.max_entry_bytes {
            return Err(TransferError::limit("max_entry_bytes"));
        }
        let next_total_bytes = counters
            .bytes
            .checked_add(read as u64)
            .ok_or_else(|| TransferError::limit_exceeded("transfer byte count overflow"))?;
        if next_total_bytes > counters.limits.max_archive_bytes {
            return Err(TransferError::limit("max_archive_bytes"));
        }
        entry_bytes = next_entry_bytes;
        counters.bytes = next_total_bytes;
        let chunk = if let Some(compressor) = compressor {
            compressor.compress(&buffer[..read]).map_err(|error| {
                TransferError::internal(format!("transfer compression failed: {error}"))
            })?
        } else {
            buffer.truncate(read);
            std::mem::take(&mut buffer)
        };
        permit.send(Ok(ExportEvent::Data(chunk)));
    }
    if entry_bytes != size {
        counters.warnings.push(TransferWarning {
            code: WarningCode::TransferSourceSizeChanged.wire_value().into(),
            message: format!(
                "Source entry `{rel_text}` reported {size} bytes but transferred {entry_bytes} bytes."
            ),
        });
    }
    send(sender, ExportEvent::EntryEnd)?;
    Ok(())
}

fn send_entry_dir(
    sender: &mpsc::Sender<Result<ExportEvent, TransferError>>,
    root_index: u32,
    rel_text: &str,
    metadata: &std::fs::Metadata,
    counters: &mut Counters,
) -> Result<(), TransferError> {
    let entry = EntryStart {
        root_index,
        rel_path: rel_text.to_string(),
        kind: EntryKind::Directory,
        size: 0,
        mode: mode_bits(metadata),
        symlink_target: None,
    };
    counters.start_entry(&entry)?;
    send(sender, ExportEvent::EntryStart(entry))?;
    send(sender, ExportEvent::EntryEnd)?;
    Ok(())
}

struct Counters {
    entries: u64,
    bytes: u64,
    limits: TransferLimits,
    warnings: remote_exec_proto::transfer::WarningAccumulator,
}

impl Counters {
    fn start_entry(&mut self, entry: &EntryStart) -> Result<(), TransferError> {
        self.entries = self
            .entries
            .checked_add(1)
            .ok_or_else(|| TransferError::limit_exceeded("transfer entry count overflow"))?;
        if self.entries > self.limits.max_entries {
            return Err(TransferError::limit("max_entries"));
        }
        check_path_budget(&entry.rel_path, self.limits.max_path_bytes)?;
        Ok(())
    }
}

fn check_path_budget(value: &str, limit: u64) -> Result<(), TransferError> {
    if value.len() as u64 > limit {
        return Err(TransferError::limit("max_path_bytes"));
    }
    Ok(())
}

fn check_receiver(
    sender: &mpsc::Sender<Result<ExportEvent, TransferError>>,
) -> Result<(), TransferError> {
    if sender.is_closed() {
        Err(TransferError::failed("transfer export cancelled"))
    } else {
        Ok(())
    }
}

fn send(
    sender: &mpsc::Sender<Result<ExportEvent, TransferError>>,
    event: ExportEvent,
) -> Result<(), TransferError> {
    sender
        .blocking_send(Ok(event))
        .map_err(|_| TransferError::internal("transfer export stream was closed"))
}

fn skipped_unsupported_warning(root_path: &Path, path: &Path) -> TransferWarning {
    let display = path.strip_prefix(root_path).unwrap_or(path);
    TransferWarning {
        code: WarningCode::TransferSkippedUnsupportedEntry
            .wire_value()
            .into(),
        message: format!(
            "Skipped unsupported transfer source entry `{}`.",
            crate::host_path::display_path(display)
        ),
    }
}

fn skipped_symlink_warning(root_path: &Path, path: &Path) -> TransferWarning {
    let display = path.strip_prefix(root_path).unwrap_or(path);
    TransferWarning {
        code: WarningCode::TransferSkippedSymlink.wire_value().into(),
        message: format!(
            "Skipped symlink transfer source entry `{}`.",
            crate::host_path::display_path(display)
        ),
    }
}

fn root_kind(
    path: &Path,
    metadata: &std::fs::Metadata,
    symlink_mode: &TransferSymlinkMode,
) -> Result<RootKind, TransferError> {
    if metadata.file_type().is_symlink() {
        match symlink_mode {
            TransferSymlinkMode::Preserve => Ok(RootKind::Symlink),
            TransferSymlinkMode::Skip => Err(TransferError::source_unsupported("")
                .with_fact(
                    "reason",
                    ExtensionValue::string("symlink_skipped_by_policy"),
                )
                .with_fact(
                    "path",
                    ExtensionValue::string(crate::host_path::display_path(path)),
                )),
            TransferSymlinkMode::Follow => {
                let target = std::fs::metadata(path).map_err(|err| map_source_error(path, err))?;
                if target.is_dir() {
                    Ok(RootKind::Directory)
                } else if target.is_file() {
                    Ok(RootKind::File)
                } else {
                    Err(TransferError::source_unsupported("")
                        .with_fact(
                            "reason",
                            ExtensionValue::string("unsupported_symlink_target"),
                        )
                        .with_fact(
                            "path",
                            ExtensionValue::string(crate::host_path::display_path(path)),
                        ))
                }
            }
        }
    } else if metadata.is_dir() {
        Ok(RootKind::Directory)
    } else if metadata.is_file() {
        Ok(RootKind::File)
    } else {
        Err(TransferError::source_unsupported("")
            .with_fact("reason", ExtensionValue::string("unsupported_source_type"))
            .with_fact(
                "path",
                ExtensionValue::string(crate::host_path::display_path(path)),
            ))
    }
}

fn root_name(path: &Path) -> Result<String, TransferError> {
    let name = path.file_name().map(Path::new).unwrap_or(path);
    Ok(source_path_text(name)?.to_owned())
}

fn mark_visited(path: &Path, visited: &mut HashSet<PathBuf>) -> Result<PathBuf, TransferError> {
    let canonical = std::fs::canonicalize(path).map_err(|error| map_source_error(path, error))?;
    if !visited.insert(canonical.clone()) {
        return Err(TransferError::source_unsupported(format!(
            "transfer source contains a symlink cycle at `{}`",
            path.display()
        ))
        .with_fact(
            "reason",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::string("symlink_cycle"),
        ));
    }
    Ok(canonical)
}

#[cfg(unix)]
fn mode_bits(metadata: &std::fs::Metadata) -> Option<u32> {
    use std::os::unix::fs::PermissionsExt;
    Some(metadata.permissions().mode() & 0o7777)
}

#[cfg(not(unix))]
fn mode_bits(_metadata: &std::fs::Metadata) -> Option<u32> {
    None
}

fn map_source_error(path: &Path, error: std::io::Error) -> TransferError {
    let code = match error.kind() {
        std::io::ErrorKind::NotFound => RpcErrorCode::TransferSourceMissing,
        std::io::ErrorKind::PermissionDenied => RpcErrorCode::FilePermissionDenied,
        _ => RpcErrorCode::FileReadFailed,
    };
    TransferError::new(code, "")
        .with_io(error)
        .with_fact("phase", ExtensionValue::string("source_read"))
        .with_fact(
            "path",
            ExtensionValue::string(crate::host_path::display_path(path)),
        )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn worker_panic_delivers_its_terminal_error_before_channel_end() {
        let (sender, mut receiver) = mpsc::channel(1);
        let data = sender.clone();
        let worker = tokio::task::spawn_blocking(move || {
            data.blocking_send(Ok(ExportEvent::Data(b"accepted data".to_vec())))
                .unwrap();
            panic!("export filesystem worker panic");
        });
        let closed = CancellationToken::new();
        supervise_export(worker, sender, closed.clone());
        assert!(matches!(
            receiver.recv().await,
            Some(Ok(ExportEvent::Data(_)))
        ));
        let failure = receiver.recv().await.unwrap().err().unwrap();
        assert!(
            failure
                .to_string()
                .contains("export filesystem worker panic")
        );
        assert!(receiver.recv().await.is_none());
        assert!(closed.is_cancelled());
    }
}
