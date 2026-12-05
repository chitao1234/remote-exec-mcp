//! Streaming import for the yamux transfer protocol.
//!
//! The destination owns root placement, collision checks, and replace cleanup.

use std::collections::BTreeSet;
use std::fs;
use std::io::{self, Write};
use std::path::{Component, Path, PathBuf};

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::transfer::{
    TransferCompression, TransferFailure, TransferLimits, TransferOverwrite,
};
use remote_exec_proto::wire_contract::{
    DestinationState, EntryKind, EntryStart, ImportOpen, Root, RootKind, TransferAccept,
    TransferComplete, TransferDestinationSymlinkMode, TransferMode,
};
use tokio::sync::{mpsc, oneshot, watch};
use tokio_util::sync::CancellationToken;

use crate::{error::TransferError, sandbox::SandboxAccess};

use super::TransferContext;
use super::destination_path::{
    DestinationPaths, destination_path_error_at, overlap, root_location,
};

use crate::path_authority::{PathAuthority, PathAuthorizationCache};
use crate::transfer::path::{destination_path_text, host_path};
use crate::transfer::transfer_error_from_sandbox_error;

const WRITER_COMMAND_DEPTH: usize = 4;

pub struct ImportPlan {
    accept: TransferAccept,
    root_paths: Vec<PathBuf>,
    overwrite: TransferOverwrite,
    destination_existed: bool,
    compression: TransferCompression,
    limits: TransferLimits,
    sandbox: Option<crate::sandbox::CompiledFilesystemSandbox>,
    changed: bool,
}

enum WriterOperation {
    BeginRoot(u32, String),
    BeginEntry(EntryStart),
    Data {
        bytes: Vec<u8>,
        body_bytes: usize,
        first: bool,
        end: bool,
    },
    EndEntry,
    Finish,
    Stop(DomainError),
}

enum WriterCommand {
    Operation {
        operation: WriterOperation,
        ack: Option<oneshot::Sender<Result<(), DomainError>>>,
    },
    Cancel,
}

type ImportOutcome = Result<TransferComplete, TransferFailure>;

/// Dropping the caller requests stopping; the supervised blocking worker owns
/// closing files and publishing its immutable outcome after it actually exits.
pub struct ImportWriter {
    command_tx: mpsc::Sender<WriterCommand>,
    stop: CancellationToken,
    outcome: watch::Receiver<Option<ImportOutcome>>,
}

impl Drop for ImportWriter {
    fn drop(&mut self) {
        // Setting the token makes the worker stop before consuming any queued
        // work. Dropping the sole sender below wakes an idle blocking_recv.
        if self.outcome.borrow().is_none() {
            self.stop.cancel();
        }
    }
}

impl ImportWriter {
    pub async fn begin_root(&self, index: u32, name: String) -> Result<(), DomainError> {
        self.command(WriterOperation::BeginRoot(index, name)).await
    }
    pub async fn begin_entry(&self, entry: EntryStart) -> Result<(), DomainError> {
        self.command(WriterOperation::BeginEntry(entry)).await
    }
    pub async fn write_data(&self, bytes: Vec<u8>) -> Result<(), DomainError> {
        let body_bytes = bytes.len();
        self.write_data_piece(bytes, body_bytes, true, true).await
    }
    pub async fn write_data_piece(
        &self,
        bytes: Vec<u8>,
        body_bytes: usize,
        first: bool,
        end: bool,
    ) -> Result<(), DomainError> {
        self.command(WriterOperation::Data {
            bytes,
            body_bytes,
            first,
            end,
        })
        .await
    }
    /// Queue a data piece without waiting for its filesystem write to finish.
    /// The caller observes write failures through `completed` while the
    /// bounded command channel preserves ordering and backpressure.
    pub async fn queue_data_piece(
        &self,
        bytes: Vec<u8>,
        body_bytes: usize,
        first: bool,
        end: bool,
    ) -> Result<(), DomainError> {
        self.enqueue(WriterOperation::Data {
            bytes,
            body_bytes,
            first,
            end,
        })
        .await
    }
    pub async fn end_entry(&self) -> Result<(), DomainError> {
        self.command(WriterOperation::EndEntry).await
    }
    pub async fn finish(&self) -> ImportOutcome {
        match self.command(WriterOperation::Finish).await {
            Ok(()) => self.completed().await,
            Err(cause) => match self.completed().await {
                Err(failure) => Err(failure),
                Ok(snapshot) => Err(TransferFailure::with_snapshot(cause, snapshot)),
            },
        }
    }
    pub fn cancel(&self) {
        if self.outcome.borrow().is_some() {
            return;
        }
        self.stop.cancel();
        // Wake an idle blocking receiver. A full queue is already a wakeup.
        let _ = self.command_tx.try_send(WriterCommand::Cancel);
    }
    pub async fn completed(&self) -> ImportOutcome {
        let mut outcome = self.outcome.clone();
        loop {
            if let Some(result) = outcome.borrow_and_update().clone() {
                return result;
            }
            if outcome.changed().await.is_err() {
                return Err(TransferFailure::unconfirmed(
                    DomainError::internal(
                        RpcErrorCode::Internal,
                        "transfer writer outcome unavailable",
                    ),
                    None,
                ));
            }
        }
    }
    pub async fn fail(&self, error: DomainError) -> TransferFailure {
        let _ = self.command(WriterOperation::Stop(error)).await;
        match self.completed().await {
            Err(error) => error,
            Ok(summary) => TransferFailure::with_snapshot(
                DomainError::new(
                    RpcErrorCode::TransferFailed,
                    "transfer ended before failure was received",
                ),
                summary,
            ),
        }
    }
    async fn command(&self, operation: WriterOperation) -> Result<(), DomainError> {
        if let Some(result) = self.outcome.borrow().as_ref() {
            return result.clone().map(|_| ()).map_err(|failure| failure.cause);
        }
        let (ack, rx) = oneshot::channel();
        if self
            .command_tx
            .send(WriterCommand::Operation {
                operation,
                ack: Some(ack),
            })
            .await
            .is_err()
        {
            return self
                .completed()
                .await
                .map(|_| ())
                .map_err(|failure| failure.cause);
        }
        match rx.await {
            Ok(result) => result,
            Err(_) => self
                .completed()
                .await
                .map(|_| ())
                .map_err(|failure| failure.cause),
        }
    }
    async fn enqueue(&self, operation: WriterOperation) -> Result<(), DomainError> {
        if let Some(result) = self.outcome.borrow().as_ref() {
            return result.clone().map(|_| ()).map_err(|failure| failure.cause);
        }
        if self
            .command_tx
            .send(WriterCommand::Operation {
                operation,
                ack: None,
            })
            .await
            .is_err()
        {
            return self
                .completed()
                .await
                .map(|_| ())
                .map_err(|failure| failure.cause);
        }
        Ok(())
    }
}

fn cancelled_error() -> DomainError {
    DomainError::new(RpcErrorCode::TransferFailed, "transfer cancelled")
}

fn check_cancel(stop: &CancellationToken) -> Result<(), TransferError> {
    if stop.is_cancelled() {
        Err(TransferError::failed("transfer cancelled"))
    } else {
        Ok(())
    }
}

/// Prepare and run on the same owned blocking worker, including create-parent.
pub async fn prepare_import(
    context: &TransferContext,
    request: ImportOpen,
) -> Result<(TransferAccept, ImportWriter), TransferFailure> {
    let context = context.clone();
    let (command_tx, command_rx) = mpsc::channel(WRITER_COMMAND_DEPTH);
    let (ready_tx, ready_rx) = oneshot::channel();
    let (outcome_tx, outcome) = watch::channel(None);
    let stop = CancellationToken::new();
    let worker_stop = stop.clone();
    let task = tokio::task::spawn_blocking(move || {
        let plan = match prepare_plan(&context, request, &worker_stop) {
            Ok(plan) => plan,
            Err(error) => {
                let error = TransferFailure::with_snapshot(error.into(), empty_partial(false));
                let _ = ready_tx.send(Err(error.clone()));
                return Err(error);
            }
        };
        let accept = plan.accept.clone();
        let mut writer = Writer::new(plan, worker_stop);
        if ready_tx.send(Ok(accept)).is_err() {
            return Err(writer.failure(cancelled_error()));
        }
        writer.run(command_rx)
    });
    // This owner survives dropping prepare_import or the stream handler. It
    // keeps the blocking task owned until all in-flight filesystem calls return.
    tokio::spawn(async move {
        let result = task.await.unwrap_or_else(|error| {
            Err(TransferFailure::unconfirmed(
                DomainError::internal(
                    RpcErrorCode::Internal,
                    format!("transfer writer task failed: {error}"),
                ),
                None,
            ))
        });
        outcome_tx.send_replace(Some(result));
    });
    let writer = ImportWriter {
        command_tx,
        stop,
        outcome,
    };
    let accept = ready_rx.await.map_err(|_| {
        TransferFailure::unconfirmed(
            DomainError::internal(RpcErrorCode::Internal, "transfer prepare stopped"),
            None,
        )
    })??;
    Ok((accept, writer))
}

fn empty_partial(changed: bool) -> TransferComplete {
    TransferComplete {
        entries: 0,
        files: 0,
        directories: 0,
        bytes: 0,
        destination_state: if changed {
            DestinationState::Partial
        } else {
            DestinationState::Unchanged
        },
        committed_roots: Vec::new(),
        warnings: Vec::new(),
    }
}

fn prepare_plan(
    context: &TransferContext,
    request: ImportOpen,
    stop: &CancellationToken,
) -> Result<ImportPlan, TransferError> {
    check_cancel(stop)?;
    if request.roots.len() as u64 > context.limits.max_entries {
        return Err(TransferError::limit("max_entries"));
    }
    if request
        .roots
        .iter()
        .any(|root| root.name.len() as u64 > context.limits.max_path_bytes)
    {
        return Err(TransferError::limit("max_path_bytes"));
    }
    if request.roots.is_empty() {
        return Err(TransferError::invalid_sequence(
            "transfer has no source roots",
        ));
    }
    if matches!(request.compression, TransferCompression::Zstd) && !context.supports_compression {
        return Err(TransferError::compression_unsupported(
            "this daemon does not support transfer compression",
        ));
    }
    let resolved = host_path(&request.destination, context.windows_posix_root.as_deref())
        .map_err(|err| TransferError::internal(err.to_string()))?;
    let requested_destination = resolved.into_path_buf();
    let destination_symlink_mode = request
        .destination_symlink_mode
        .unwrap_or(TransferDestinationSymlinkMode::Replace);
    let requested_metadata = match fs::symlink_metadata(&requested_destination) {
        Ok(metadata) => Some(metadata),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => None,
        Err(error) => {
            return Err(destination_path_error_at(
                &requested_destination,
                crate::error::io_context(
                    error,
                    format!(
                        "inspecting transfer destination `{}`",
                        requested_destination.display()
                    ),
                ),
            ));
        }
    };
    let destination_is_symlink = requested_metadata
        .as_ref()
        .is_some_and(|metadata| metadata.file_type().is_symlink());
    if destination_is_symlink
        && destination_symlink_mode == TransferDestinationSymlinkMode::Follow
        && request.overwrite == TransferOverwrite::Fail
    {
        return Err(TransferError::destination_exists(format!(
            "destination entry `{}` conflicts with an existing entry",
            requested_destination.display()
        )));
    }
    let destination = if destination_symlink_mode == TransferDestinationSymlinkMode::Follow
        && destination_is_symlink
    {
        let followed = fs::metadata(&requested_destination).map_err(|error| {
            TransferError::destination_unsupported(format!(
                "destination symlink `{}` does not resolve to an existing file or directory: {error}",
                requested_destination.display()
            ))
        })?;
        if !followed.is_dir() && !followed.is_file() {
            return Err(TransferError::destination_unsupported(format!(
                "destination symlink `{}` does not target a regular file or directory",
                requested_destination.display()
            )));
        }
        root_location(&requested_destination, true)
            .map_err(|error| destination_path_error_at(&requested_destination, error))?
    } else {
        requested_destination.clone()
    };
    PathAuthority::for_sandbox(context.sandbox.as_ref())
        .authorize_entry_cached(
            &mut PathAuthorizationCache::default(),
            &destination,
            SandboxAccess::Write,
        )
        .map_err(|error| {
            transfer_error_from_sandbox_error(
                "transfer destination path",
                &request.destination,
                error,
            )
        })?;
    let destination_metadata = if destination_is_symlink
        && destination_symlink_mode == TransferDestinationSymlinkMode::Follow
    {
        Some(
            fs::symlink_metadata(&destination)
                .map_err(|error| destination_path_error_at(&destination, error))?,
        )
    } else {
        requested_metadata
    };
    let destination_is_dir = destination_metadata
        .as_ref()
        .map(|metadata| metadata.is_dir())
        .unwrap_or(false);
    let destination_existed = destination_metadata.is_some();

    if destination_is_symlink
        && destination_symlink_mode == TransferDestinationSymlinkMode::Follow
        && request.mode == TransferMode::Auto
        && request.roots.len() == 1
        && request.roots[0].kind == RootKind::Directory
        && !destination_is_dir
    {
        return Err(TransferError::destination_unsupported(
            "auto transfer cannot copy a directory source to a file destination",
        ));
    }

    let (destination_mode, root_paths) = resolve_destination(
        &destination,
        destination_is_dir,
        request.mode,
        &request.roots,
    )?;
    let mut locations = Vec::with_capacity(root_paths.len());
    for path in &root_paths {
        check_cancel(stop)?;
        let location =
            root_location(path, false).map_err(|error| destination_path_error_at(path, error))?;
        // These locations are also sent back to the source and used for
        // overlap checks. Never report a different, lossy path.
        destination_path_text(&location)?;
        locations.push(location);
    }
    for (index, path) in locations.iter().enumerate() {
        for other in &locations[..index] {
            check_cancel(stop)?;
            if overlap(path, other) {
                return Err(TransferError::destination_exists(
                    "transfer destination roots overlap",
                ));
            }
        }
    }
    if request.source_endpoint_id == format!("{}/{}", context.daemon_id, context.daemon_instance_id)
    {
        for root in &request.roots {
            check_cancel(stop)?;
            let source = root.source_path.as_ref().ok_or_else(|| {
                TransferError::invalid_sequence(
                    "same-instance transfer requires a source root location",
                )
            })?;
            let source = Path::new(source);
            if !source.is_absolute() {
                return Err(TransferError::invalid_sequence(
                    "source root location must be absolute",
                ));
            }
            for destination in &locations {
                check_cancel(stop)?;
                if overlap(source, destination) {
                    return Err(TransferError::destination_exists(
                        "transfer source and destination roots overlap",
                    ));
                }
            }
        }
    }
    prepare_destination(&destination, request.create_parent, stop)?;

    let root_paths = locations;
    let root_plan = root_plan(&root_paths)?;
    let resolved_destination = if root_paths.len() == 1 {
        destination_path_text(&root_paths[0])?.to_owned()
    } else {
        destination_path_text(&destination)?.to_owned()
    };
    let accept = TransferAccept {
        destination_mode,
        resolved_destination,
        root_plan,
        compression: request.compression,
    };
    let plan = ImportPlan {
        accept: accept.clone(),
        root_paths,
        overwrite: request.overwrite,
        destination_existed,
        compression: request.compression,
        limits: context.limits,
        sandbox: context.sandbox.clone(),
        changed: false,
    };
    Ok(plan)
}

fn resolve_destination(
    destination: &Path,
    destination_is_dir: bool,
    mode: TransferMode,
    roots: &[Root],
) -> Result<(TransferMode, Vec<PathBuf>), TransferError> {
    match mode {
        TransferMode::Exact => {
            if roots.len() != 1 {
                return Err(TransferError::invalid_sequence(
                    "exact transfer destination accepts one source root",
                ));
            }
            Ok((TransferMode::Exact, vec![destination.to_path_buf()]))
        }
        TransferMode::IntoDirectory => {
            if destination_is_dir || !destination.exists() {
                Ok((
                    TransferMode::IntoDirectory,
                    directory_root_paths(destination, roots)?,
                ))
            } else {
                Err(TransferError::destination_unsupported(
                    "into_directory destination must be a directory",
                ))
            }
        }
        TransferMode::Auto => {
            if destination_is_dir || roots.len() > 1 {
                Ok((
                    TransferMode::IntoDirectory,
                    directory_root_paths(destination, roots)?,
                ))
            } else {
                if roots.len() != 1 {
                    return Err(TransferError::invalid_sequence(
                        "auto transfer destination accepts one source root unless the destination is a directory",
                    ));
                }
                Ok((TransferMode::Exact, vec![destination.to_path_buf()]))
            }
        }
    }
}

fn prepare_destination(
    destination: &Path,
    create_parent: bool,
    stop: &CancellationToken,
) -> Result<(), TransferError> {
    let parent = destination.parent().ok_or_else(|| {
        TransferError::invalid_sequence("transfer destination has no parent directory")
    })?;
    if !parent.as_os_str().is_empty() && !parent.exists() {
        if !create_parent {
            return Err(TransferError::parent_missing(format!(
                "destination parent `{}` does not exist",
                parent.display()
            )));
        }
        // Creation is deferred until the first accepted entry. Preparation and
        // overlap validation therefore cannot modify the destination.
        check_cancel(stop)?;
    }
    Ok(())
}

fn root_plan(root_paths: &[PathBuf]) -> Result<Vec<String>, TransferError> {
    root_paths
        .iter()
        .map(|path| {
            destination_path_text(path.file_name().map(Path::new).unwrap_or(path))
                .map(str::to_owned)
        })
        .collect()
}

fn directory_root_paths(destination: &Path, roots: &[Root]) -> Result<Vec<PathBuf>, TransferError> {
    if roots.iter().any(|root| root.kind == RootKind::Multiple) {
        return Err(TransferError::invalid_sequence(
            "multiple sources must be expanded before the import",
        ));
    }
    let mut seen = BTreeSet::new();
    let mut paths = Vec::with_capacity(roots.len());
    for root in roots {
        let name = root.name.as_str();
        validate_wire_component(name)?;
        if name.is_empty()
            || name == "."
            || name == ".."
            || name.contains('/')
            || (cfg!(windows) && name.contains('\\'))
        {
            return Err(TransferError::invalid_sequence(format!(
                "source root name `{}` is not a valid destination name",
                root.name
            )));
        }
        if !seen.insert(name.to_string()) {
            return Err(TransferError::destination_exists(format!(
                "duplicate transfer source root `{name}`"
            )));
        }
        paths.push(destination.join(name));
    }
    Ok(paths)
}

struct Writer {
    plan: ImportPlan,
    current: Option<CurrentEntry>,
    written: Vec<BTreeSet<PathBuf>>,
    // Root locations are refreshed at their own start, then retained for later
    // overlap checks. External changes to earlier roots are not re-resolved.
    started_locations: Vec<Option<PathBuf>>,
    entries: u64,
    files: u64,
    directories: u64,
    bytes: u64,
    committed_roots: Vec<String>,
    current_root: Option<usize>,
    auth_cache: PathAuthorizationCache,
    stop: CancellationToken,
    destination_paths: DestinationPaths,
    directory_modes: Vec<Vec<(PathBuf, Option<u32>)>>,
    entries_started: u64,
    decoder: Option<ChunkDecoder>,
}

// The sequential writer owns both the context and its scratch until the actual
// file write completes. Each RawData remains an independent compressed frame.
struct ChunkDecoder {
    context: zstd::stream::raw::Decoder<'static>,
    output: Vec<u8>,
    active: Option<DecodeProgress>,
}

struct DecodeProgress {
    limit: usize,
    written: usize,
    remaining: Option<usize>,
}

impl ChunkDecoder {
    fn new() -> Result<Self, TransferError> {
        let mut context = zstd::stream::raw::Decoder::new().map_err(decompression_error)?;
        context
            .set_parameter(zstd::zstd_safe::DParameter::WindowLogMax(21))
            .map_err(decompression_error)?;
        Ok(Self {
            context,
            output: Vec::new(),
            active: None,
        })
    }

    fn decode_piece(
        &mut self,
        bytes: &[u8],
        limit: usize,
        first: bool,
        end: bool,
    ) -> Result<Option<&[u8]>, TransferError> {
        use zstd::stream::raw::Operation;
        if first {
            if self.active.is_some() {
                return Err(TransferError::invalid_sequence(
                    "compressed RawData overlaps a pending message",
                ));
            }
            self.context.reinit().map_err(decompression_error)?;
            self.output.resize(limit + 1, 0);
            self.active = Some(DecodeProgress {
                limit,
                written: 0,
                remaining: None,
            });
        }
        let active = self.active.as_mut().ok_or_else(|| {
            TransferError::invalid_sequence("compressed RawData continuation has no start")
        })?;
        let mut read = 0;
        loop {
            if active.remaining == Some(0) {
                if read == bytes.len() {
                    break;
                }
                self.context.reinit().map_err(decompression_error)?;
            }
            let status = self
                .context
                .run_on_buffers(
                    &bytes[read..],
                    &mut self.output[active.written..active.limit + 1],
                )
                .map_err(decompression_error)?;
            read += status.bytes_read;
            active.written += status.bytes_written;
            active.remaining = Some(status.remaining);
            if active.written > active.limit {
                return Err(TransferError::limit_exceeded(
                    "decompressed transfer data exceeds its local byte budget",
                ));
            }
            if status.bytes_read == 0 && status.bytes_written == 0 {
                if read != bytes.len() {
                    return Err(TransferError::invalid_sequence(
                        "transfer decompressor made no progress",
                    ));
                }
                break;
            }
        }
        if !end {
            return Ok(None);
        }
        let active = self.active.take().unwrap();
        if active.remaining != Some(0) {
            return Err(TransferError::invalid_sequence(
                "transfer decompression failed: incomplete frame",
            ));
        }
        Ok(Some(&self.output[..active.written]))
    }
}

fn decompression_error(error: std::io::Error) -> TransferError {
    TransferError::invalid_sequence(format!("transfer decompression failed: {error}"))
}

enum CurrentEntry {
    File(FileEntry),
    Directory { path: PathBuf, mode: Option<u32> },
    Symlink,
}

struct FileEntry {
    path: PathBuf,
    written: u64,
    file: fs::File,
    mode: Option<u32>,
}

impl Writer {
    fn new(plan: ImportPlan, stop: CancellationToken) -> Self {
        let root_count = plan.root_paths.len();
        Self {
            plan,
            current: None,
            written: vec![BTreeSet::new(); root_count],
            started_locations: vec![None; root_count],
            entries: 0,
            files: 0,
            directories: 0,
            bytes: 0,
            committed_roots: Vec::new(),
            current_root: None,
            auth_cache: PathAuthorizationCache::default(),
            stop,
            destination_paths: DestinationPaths::default(),
            directory_modes: vec![Vec::new(); root_count],
            entries_started: 0,
            decoder: None,
        }
    }

    fn run(&mut self, mut rx: mpsc::Receiver<WriterCommand>) -> ImportOutcome {
        while let Some(command) = rx.blocking_recv() {
            let WriterCommand::Operation { operation, ack } = command else {
                // Cancel is a control-plane wake, not a failed writer operation.
                let error = self.failure(cancelled_error());
                return Err(error);
            };
            if self.stop.is_cancelled() || ack.as_ref().is_some_and(oneshot::Sender::is_closed) {
                let error = self.failure(cancelled_error());
                if let Some(ack) = ack {
                    let _ = ack.send(Err(error.cause.clone()));
                }
                return Err(error);
            }
            let result = match operation {
                WriterOperation::BeginRoot(index, name) => self.begin_root(index, &name),
                WriterOperation::BeginEntry(entry) => self.begin_entry(entry),
                WriterOperation::Data {
                    bytes,
                    body_bytes,
                    first,
                    end,
                } => self.write_data(&bytes, body_bytes, first, end),
                WriterOperation::EndEntry => self.end_entry(),
                WriterOperation::Finish => {
                    let result = self.finish().map_err(|error| self.failure(error.into()));
                    if let Some(ack) = ack {
                        let _ = ack.send(
                            result
                                .as_ref()
                                .map(|_| ())
                                .map_err(|failure| failure.cause.clone()),
                        );
                    }
                    return result;
                }
                WriterOperation::Stop(error) => {
                    let error = self.failure(error);
                    if let Some(ack) = ack {
                        let _ = ack.send(Err(error.cause.clone()));
                    }
                    return Err(error);
                }
            };
            match result {
                Ok(()) => {
                    if let Some(ack) = ack {
                        let _ = ack.send(Ok(()));
                    }
                }
                Err(error) => {
                    let error = self.failure(error.into());
                    if let Some(ack) = ack {
                        let _ = ack.send(Err(error.cause.clone()));
                    }
                    return Err(error);
                }
            }
        }
        Err(self.failure(cancelled_error()))
    }

    fn failure(&mut self, error: DomainError) -> TransferFailure {
        self.current.take();
        // Best-effort mode restoration releases what this failed operation
        // still owns. It must not revise the already determined partial result.
        let partial = self.partial();
        if !self.stop.is_cancelled() {
            for index in 0..self.directory_modes.len() {
                while !self.directory_modes[index].is_empty() && !self.stop.is_cancelled() {
                    if let Err(cleanup) = self.finalize_directories(index) {
                        if self.stop.is_cancelled() {
                            break;
                        }
                        let failed = self.directory_modes[index].pop();
                        let path = failed.as_ref().map(|(path, _)| path.display().to_string());
                        tracing::warn!(?path, %cleanup, "failed to restore transfer directory mode after primary failure");
                    }
                }
            }
        }
        TransferFailure::with_snapshot(error, partial)
    }

    fn begin_root(&mut self, root_index: u32, name: &str) -> Result<(), TransferError> {
        let index = root_index as usize;
        if index >= self.plan.root_paths.len() {
            return Err(TransferError::invalid_sequence(
                "transfer referenced an unknown root",
            ));
        }
        if self.started_locations[index].is_some() {
            return Err(TransferError::invalid_sequence(
                "transfer root started twice",
            ));
        }
        if self.plan.accept.root_plan.get(index).map(String::as_str) != Some(name) {
            return Err(TransferError::invalid_sequence(
                "transfer root name does not match the plan",
            ));
        }
        if self.current.is_some() {
            return Err(TransferError::invalid_sequence(
                "transfer root changed during an open entry",
            ));
        }
        check_cancel(&self.stop)?;
        let root_path = &self.plan.root_paths[index];
        let location = root_location(root_path, false)
            .map_err(|error| destination_path_error_at(root_path, error))?;
        for earlier in self.started_locations.iter().flatten() {
            check_cancel(&self.stop)?;
            if overlap(&location, earlier) {
                return Err(TransferError::destination_exists(
                    "transfer destination roots alias an earlier root",
                ));
            }
        }
        if self.plan.overwrite != TransferOverwrite::Replace {
            self.commit_current_root()?;
        }
        self.started_locations[index] = Some(location);
        self.current_root = Some(index);
        Ok(())
    }

    fn begin_entry(&mut self, entry: EntryStart) -> Result<(), TransferError> {
        check_cancel(&self.stop)?;
        if self.current.is_some() {
            return Err(TransferError::invalid_sequence(
                "transfer entry already open",
            ));
        }
        let index = entry.root_index as usize;
        if index >= self.plan.root_paths.len() || self.current_root != Some(index) {
            return Err(TransferError::invalid_sequence(
                "transfer entry referenced an unknown root",
            ));
        }
        self.entries_started = self
            .entries_started
            .checked_add(1)
            .ok_or_else(|| TransferError::limit_exceeded("entry count overflow"))?;
        if self.entries_started > self.plan.limits.max_entries {
            return Err(TransferError::limit("max_entries"));
        }
        if entry.rel_path.len() as u64 > self.plan.limits.max_path_bytes {
            return Err(TransferError::limit("max_path_bytes"));
        }
        let rel = safe_relative_path(&entry.rel_path)?;
        let root = self.plan.root_paths[index].clone();
        let path = self
            .destination_paths
            .entry(&root, &rel, self.plan.limits.max_entries)?;
        let actual_rel = path
            .strip_prefix(&root)
            .map_err(|_| TransferError::internal("destination escaped its root"))?;
        self.authorize_destination_path(&path)?;
        if entry.kind == EntryKind::Symlink && entry.symlink_target.is_none() {
            return Err(TransferError::invalid_sequence(
                "symlink entry is missing a target",
            ));
        }
        if !self.written[index].insert(path_key(actual_rel)) {
            return Err(TransferError::destination_exists(format!(
                "duplicate transfer entry `{}`",
                entry.rel_path
            )));
        }
        self.ensure_parent(&path)?;

        let existing = match fs::symlink_metadata(&path) {
            Ok(metadata) => Some(metadata),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => None,
            Err(error) => return Err(destination_path_error_at(&path, error)),
        };
        if let Some(metadata) = &existing {
            if self.plan.overwrite == TransferOverwrite::Fail {
                return self.collision(&path);
            }
            let link = metadata.file_type().is_symlink();
            let type_conflict = metadata.is_dir() != (entry.kind == EntryKind::Directory);
            if link || entry.kind == EntryKind::Symlink || type_conflict {
                if metadata.is_dir() && self.plan.overwrite != TransferOverwrite::Replace {
                    return self.collision(&path);
                }
                if type_conflict
                    && !link
                    && entry.kind != EntryKind::Symlink
                    && self.plan.overwrite != TransferOverwrite::Replace
                {
                    return self.collision(&path);
                }
                remove_existing(
                    &path,
                    self.plan.sandbox.as_ref(),
                    &mut self.auth_cache,
                    &self.stop,
                    &mut self.plan.changed,
                )?;
            }
        }
        match entry.kind {
            EntryKind::Directory => {
                check_cancel(&self.stop)?;
                self.plan.changed = true;
                fs::create_dir_all(&path)
                    .map_err(|error| destination_write_error(&path, "destination_mkdir", error))?;
                self.current = Some(CurrentEntry::Directory {
                    path: path.clone(),
                    mode: entry.mode,
                });
            }
            EntryKind::File => {
                check_cancel(&self.stop)?;
                self.plan.changed = true;
                let file = fs::File::create(&path)
                    .map_err(|error| destination_write_error(&path, "destination_open", error))?;
                self.current = Some(CurrentEntry::File(FileEntry {
                    path: path.clone(),
                    written: 0,
                    file,
                    mode: entry.mode,
                }));
            }
            EntryKind::Symlink => {
                let target = entry.symlink_target.expect("validated symlink target");
                check_cancel(&self.stop)?;
                self.plan.changed = true;
                create_symlink(&target, &path)?;
                self.current = Some(CurrentEntry::Symlink);
            }
        }
        self.destination_paths
            .remember(&path)
            .map_err(|error| destination_path_error_at(&path, error))?;
        Ok(())
    }

    fn authorize_destination_path(&mut self, path: &Path) -> Result<(), TransferError> {
        let Some(sandbox) = self.plan.sandbox.as_ref() else {
            return Ok(());
        };
        PathAuthority::for_sandbox(Some(sandbox))
            .authorize_entry_cached(&mut self.auth_cache, path, SandboxAccess::Write)
            .map_err(|error| {
                transfer_error_from_sandbox_error(
                    "transfer destination path",
                    &crate::host_path::display_path(path),
                    error,
                )
            })
    }

    fn write_data(
        &mut self,
        bytes: &[u8],
        body_bytes: usize,
        first: bool,
        end: bool,
    ) -> Result<(), TransferError> {
        check_cancel(&self.stop)?;
        let Some(CurrentEntry::File(current)) = self.current.as_mut() else {
            return Err(TransferError::invalid_sequence(
                "transfer data arrived without a file entry",
            ));
        };
        let entry_remaining = self
            .plan
            .limits
            .max_entry_bytes
            .checked_sub(current.written)
            .ok_or_else(|| TransferError::limit_exceeded("entry byte limit exhausted"))?;
        let total_remaining = self
            .plan
            .limits
            .max_archive_bytes
            .checked_sub(self.bytes)
            .ok_or_else(|| TransferError::limit_exceeded("transfer byte budget exhausted"))?;
        let data = match self.plan.compression {
            TransferCompression::None => {
                if first && body_bytes as u64 > entry_remaining {
                    return Err(TransferError::limit("max_entry_bytes"));
                }
                if first && body_bytes as u64 > total_remaining {
                    return Err(TransferError::limit("max_archive_bytes"));
                }
                bytes
            }
            TransferCompression::Zstd => {
                let limit = entry_remaining
                    .min(total_remaining)
                    .min(remote_exec_proto::transfer::TRANSFER_CHUNK_BYTES as u64);
                if self.decoder.is_none() {
                    self.decoder = Some(ChunkDecoder::new()?);
                }
                match self.decoder.as_mut().unwrap().decode_piece(
                    bytes,
                    limit as usize,
                    first,
                    end,
                )? {
                    Some(decoded) => decoded,
                    None => return Ok(()),
                }
            }
        };
        if data.len() as u64 > entry_remaining {
            return Err(TransferError::limit("max_entry_bytes"));
        }
        if data.len() as u64 > total_remaining {
            return Err(TransferError::limit("max_archive_bytes"));
        }
        let mut remaining = data;
        while !remaining.is_empty() {
            check_cancel(&self.stop)?;
            let written = match current.file.write(remaining) {
                Ok(written) => written,
                Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                Err(error) => {
                    return Err(destination_write_error(
                        &current.path,
                        "destination_write",
                        error,
                    ));
                }
            };
            if written == 0 {
                return Err(destination_write_error(
                    &current.path,
                    "destination_write",
                    io::Error::from(io::ErrorKind::WriteZero),
                ));
            }
            current.written += written as u64;
            self.bytes += written as u64;
            remaining = &remaining[written..];
        }
        Ok(())
    }

    fn end_entry(&mut self) -> Result<(), TransferError> {
        check_cancel(&self.stop)?;
        match self.current.take().ok_or_else(|| {
            TransferError::invalid_sequence("transfer entry ended without starting")
        })? {
            CurrentEntry::File(mut current) => {
                current.file.flush().map_err(|error| {
                    destination_write_error(&current.path, "destination_flush", error)
                })?;
                check_cancel(&self.stop)?;
                set_path_mode(&current.path, current.mode)?;
            }
            CurrentEntry::Directory { path, mode } => {
                let index = self
                    .current_root
                    .ok_or_else(|| TransferError::internal("directory has no current root"))?;
                self.directory_modes[index].push((path, mode));
                return Ok(());
            }
            CurrentEntry::Symlink => {}
        }
        self.files += 1;
        self.entries += 1;
        Ok(())
    }

    fn finish(&mut self) -> Result<TransferComplete, TransferError> {
        if self.current.is_some() {
            return Err(TransferError::invalid_sequence(
                "transfer ended during an open entry",
            ));
        }
        check_cancel(&self.stop)?;
        if self.started_locations.iter().any(Option::is_none) {
            return Err(TransferError::invalid_sequence(
                "transfer ended without all negotiated roots",
            ));
        }
        if self.plan.overwrite == TransferOverwrite::Replace {
            for index in 0..self.plan.root_paths.len() {
                check_cancel(&self.stop)?;
                remove_unwritten(
                    &self.plan.root_paths[index],
                    &self.written[index],
                    &self.stop,
                    &mut self.plan.changed,
                    self.plan.sandbox.as_ref(),
                    &mut self.auth_cache,
                )?;
                self.finalize_directories(index)?;
                self.committed_roots
                    .push(destination_path_text(&self.plan.root_paths[index])?.to_owned());
            }
            self.current_root = None;
        } else {
            self.commit_current_root()?;
        }
        let destination_state = if !self.plan.destination_existed {
            DestinationState::Created
        } else if self.plan.overwrite == TransferOverwrite::Replace {
            DestinationState::Replaced
        } else {
            DestinationState::Merged
        };
        let directories = self.directories;
        Ok(TransferComplete {
            entries: self.entries,
            files: self.files,
            directories,
            bytes: self.bytes,
            destination_state,
            committed_roots: std::mem::take(&mut self.committed_roots),
            warnings: Vec::new(),
        })
    }

    fn finalize_directories(&mut self, index: usize) -> Result<(), TransferError> {
        self.directory_modes[index].sort_by_key(|(path, _)| path.components().count());
        while let Some((path, mode)) = self.directory_modes[index].last() {
            check_cancel(&self.stop)?;
            set_path_mode(path, *mode)?;
            self.directory_modes[index].pop();
            self.directories += 1;
            self.entries += 1;
        }
        Ok(())
    }

    fn commit_current_root(&mut self) -> Result<(), TransferError> {
        if let Some(index) = self.current_root {
            self.finalize_directories(index)?;
            self.current_root = None;
            self.committed_roots
                .push(destination_path_text(&self.plan.root_paths[index])?.to_owned());
        }
        Ok(())
    }

    fn partial(&mut self) -> TransferComplete {
        let directories = self.directories;
        TransferComplete {
            entries: self.entries,
            files: self.files,
            directories,
            bytes: self.bytes,
            destination_state: if self.plan.changed {
                DestinationState::Partial
            } else {
                DestinationState::Unchanged
            },
            committed_roots: std::mem::take(&mut self.committed_roots),
            warnings: Vec::new(),
        }
    }

    fn ensure_parent(&mut self, path: &Path) -> Result<(), TransferError> {
        let Some(parent) = path.parent() else {
            return Ok(());
        };
        if parent.as_os_str().is_empty() || parent.exists() {
            return Ok(());
        }
        check_cancel(&self.stop)?;
        self.plan.changed = true;
        fs::create_dir_all(parent).map_err(|err| {
            TransferError::internal(format!(
                "unable to create destination parent `{}`: {err}",
                parent.display()
            ))
        })
    }

    fn collision(&self, path: &Path) -> Result<(), TransferError> {
        Err(TransferError::destination_exists("").with_fact(
            "path",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::string(
                crate::host_path::display_path(path),
            ),
        ))
    }
}

fn path_key(path: &Path) -> PathBuf {
    path.components()
        .filter_map(|component| match component {
            Component::Normal(value) => Some(value),
            _ => None,
        })
        .collect()
}

fn safe_relative_path(value: &str) -> Result<PathBuf, TransferError> {
    if value.is_empty() {
        return Ok(PathBuf::new());
    }
    if cfg!(windows) && value.contains('\\') {
        return Err(TransferError::invalid_sequence(
            "Windows destination cannot represent a backslash component",
        ));
    }
    let path = Path::new(value);
    if path.is_absolute() {
        return Err(TransferError::invalid_sequence(
            "transfer entry path must be relative",
        ));
    }
    let mut safe = PathBuf::new();
    for component in path.components() {
        match component {
            Component::Normal(value) => {
                validate_wire_component(&value.to_string_lossy())?;
                safe.push(value);
            }
            Component::CurDir => {}
            Component::ParentDir | Component::RootDir | Component::Prefix(_) => {
                return Err(TransferError::invalid_sequence(
                    "transfer entry path escapes its root",
                ));
            }
        }
    }
    Ok(safe)
}

fn validate_wire_component(value: &str) -> Result<(), TransferError> {
    if cfg!(windows) {
        let stem = value
            .split('.')
            .next()
            .unwrap_or_default()
            .to_ascii_uppercase();
        let device = matches!(stem.as_str(), "CON" | "PRN" | "AUX" | "NUL")
            || ((stem.starts_with("COM") || stem.starts_with("LPT"))
                && stem.len() == 4
                && matches!(stem.as_bytes()[3], b'1'..=b'9'));
        if device
            || value.ends_with(['.', ' '])
            || value.chars().any(|c| c < ' ' || "\\<>:\"|?*".contains(c))
        {
            return Err(TransferError::destination_unsupported(format!(
                "Windows destination cannot represent source component `{value}`"
            )));
        }
    }
    Ok(())
}

fn remove_existing(
    path: &Path,
    sandbox: Option<&crate::sandbox::CompiledFilesystemSandbox>,
    cache: &mut PathAuthorizationCache,
    stop: &CancellationToken,
    changed: &mut bool,
) -> Result<(), TransferError> {
    check_cancel(stop)?;
    let metadata =
        fs::symlink_metadata(path).map_err(|error| destination_path_error_at(path, error))?;
    if let Some(sandbox) = sandbox.filter(|sandbox| !sandbox.is_unrestricted(SandboxAccess::Write))
    {
        PathAuthority::for_sandbox(Some(sandbox))
            .authorize_entry_cached(cache, path, SandboxAccess::Write)
            .map_err(|error| {
                transfer_error_from_sandbox_error(
                    "transfer deletion",
                    &crate::host_path::display_path(path),
                    error,
                )
            })?;
        if metadata.is_dir() {
            for child in
                fs::read_dir(path).map_err(|error| destination_path_error_at(path, error))?
            {
                let child = child.map_err(|error| destination_path_error_at(path, error))?;
                remove_existing(&child.path(), Some(sandbox), cache, stop, changed)?;
            }
            check_cancel(stop)?;
            *changed = true;
            return fs::remove_dir(path)
                .map_err(|error| destination_write_error(path, "destination_remove", error));
        }
    }
    check_cancel(stop)?;
    *changed = true;
    if metadata.is_dir() {
        fs::remove_dir_all(path)
    } else {
        fs::remove_file(path)
    }
    .map_err(|error| destination_write_error(path, "destination_remove", error))
}

fn remove_unwritten(
    root: &Path,
    written: &BTreeSet<PathBuf>,
    stop: &CancellationToken,
    changed: &mut bool,
    sandbox: Option<&crate::sandbox::CompiledFilesystemSandbox>,
    cache: &mut PathAuthorizationCache,
) -> Result<(), TransferError> {
    let metadata = match fs::symlink_metadata(root) {
        Ok(metadata) => metadata,
        Err(err) if err.kind() == std::io::ErrorKind::NotFound => return Ok(()),
        Err(err) => return Err(TransferError::internal(err.to_string())),
    };
    if !metadata.is_dir() {
        return Ok(());
    }
    remove_unwritten_children(root, root, written, stop, changed, sandbox, cache)
}

fn remove_unwritten_children(
    root: &Path,
    directory: &Path,
    written: &BTreeSet<PathBuf>,
    stop: &CancellationToken,
    changed: &mut bool,
    sandbox: Option<&crate::sandbox::CompiledFilesystemSandbox>,
    cache: &mut PathAuthorizationCache,
) -> Result<(), TransferError> {
    let entries = fs::read_dir(directory).map_err(|err| {
        TransferError::internal(format!(
            "unable to inspect destination directory `{}`: {err}",
            directory.display()
        ))
    })?;
    for entry in entries {
        check_cancel(stop)?;
        let entry = entry.map_err(|err| TransferError::internal(err.to_string()))?;
        let path = entry.path();
        let rel = path
            .strip_prefix(root)
            .map_err(|_| TransferError::internal("destination entry escaped its root"))?;
        if !written.contains(&path_key(rel)) {
            remove_existing(&path, sandbox, cache, stop, changed)?;
            continue;
        }
        let metadata =
            fs::symlink_metadata(&path).map_err(|err| TransferError::internal(err.to_string()))?;
        if metadata.is_dir() {
            remove_unwritten_children(root, &path, written, stop, changed, sandbox, cache)?;
        }
    }
    Ok(())
}

#[cfg(unix)]
fn set_path_mode(path: &Path, mode: Option<u32>) -> Result<(), TransferError> {
    use std::os::unix::fs::PermissionsExt;
    if let Some(mode) = mode {
        fs::set_permissions(path, fs::Permissions::from_mode(mode & 0o7777))
            .map_err(|error| destination_write_error(path, "destination_mode", error))?;
    }
    Ok(())
}

#[cfg(not(unix))]
fn set_path_mode(_path: &Path, _mode: Option<u32>) -> Result<(), TransferError> {
    Ok(())
}

#[cfg(unix)]
fn create_symlink(target: &str, path: &Path) -> Result<(), TransferError> {
    std::os::unix::fs::symlink(target, path)
        .map_err(|error| destination_write_error(path, "destination_symlink", error))
}

#[cfg(not(unix))]
fn create_symlink(_target: &str, path: &Path) -> Result<(), TransferError> {
    Err(TransferError::destination_unsupported(format!(
        "destination symlink `{}` is not supported on this host",
        path.display()
    )))
}

fn destination_write_error(path: &Path, phase: &str, error: io::Error) -> TransferError {
    let code = match error.kind() {
        io::ErrorKind::PermissionDenied => RpcErrorCode::FilePermissionDenied,
        io::ErrorKind::AlreadyExists => RpcErrorCode::TransferDestinationExists,
        _ => RpcErrorCode::FileWriteFailed,
    };
    TransferError::new(code, "")
        .with_io(error)
        .with_fact("phase", ExtensionValue::string(phase))
        .with_fact(
            "path",
            ExtensionValue::string(crate::host_path::display_path(path)),
        )
}

#[cfg(test)]
mod decoder_tests {
    use super::*;

    #[test]
    fn destination_io_failure_keeps_system_and_path_facts() {
        let path = Path::new("destination/file");
        let error = destination_path_error_at(
            path,
            std::io::Error::from(std::io::ErrorKind::PermissionDenied),
        );
        let error: remote_exec_proto::error::Error = error.into();
        assert_eq!(error.code.as_str(), "file_permission_denied");
        assert_eq!(
            error.details.get("path").and_then(|value| value.as_str()),
            Some("destination/file")
        );
        assert_eq!(
            error.details.get("phase").and_then(|value| value.as_str()),
            Some("destination_io")
        );
        assert_eq!(
            error.system.as_ref().map(|system| system.kind.as_str()),
            Some("permission_denied")
        );
    }

    #[test]
    fn native_out_of_memory_is_not_misreported_as_a_transfer_limit() {
        let error = destination_path_error_at(
            Path::new("destination/file"),
            std::io::Error::from(std::io::ErrorKind::OutOfMemory),
        );
        let error: remote_exec_proto::error::Error = error.into();
        assert_eq!(error.code.as_str(), "internal_error");
        assert_eq!(
            error.system.as_ref().map(|system| system.kind.as_str()),
            Some("out_of_memory")
        );
        assert!(error.details.get("limit_resource").is_none());
    }

    fn compressed(bytes: &[u8]) -> Vec<u8> {
        let mut encoder = zstd::stream::Encoder::new(Vec::new(), 1).unwrap();
        encoder.include_checksum(true).unwrap();
        encoder.write_all(bytes).unwrap();
        encoder.finish().unwrap()
    }

    fn payload(length: usize) -> Vec<u8> {
        let mut state = 0x9e3779b9u32;
        (0..length)
            .map(|_| {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                state as u8
            })
            .collect()
    }

    #[test]
    fn compressed_unit_spans_pieces_and_concatenated_frames_without_early_output() {
        let original = payload(remote_exec_proto::transfer::TRANSFER_CHUNK_BYTES);
        let mut encoded = compressed(&original[..100_000]);
        encoded.extend(compressed(&original[100_000..]));
        let mut decoder = ChunkDecoder::new().unwrap();
        let count = encoded.chunks(64 * 1024).count();
        for (index, piece) in encoded.chunks(64 * 1024).enumerate() {
            let decoded = decoder
                .decode_piece(piece, original.len(), index == 0, index + 1 == count)
                .unwrap();
            if index + 1 == count {
                assert_eq!(decoded.unwrap(), original);
            } else {
                assert!(decoded.is_none());
            }
        }
    }

    #[test]
    fn checksum_truncation_and_cumulative_output_budget_reject_the_entire_unit() {
        let original = payload(remote_exec_proto::transfer::TRANSFER_CHUNK_BYTES);
        let encoded = compressed(&original);
        for truncate in [false, true] {
            let mut bad = encoded.clone();
            if truncate {
                bad.pop();
            } else {
                *bad.last_mut().unwrap() ^= 1;
            }
            let mut decoder = ChunkDecoder::new().unwrap();
            assert!(
                decoder
                    .decode_piece(&bad[..bad.len() - 8], original.len(), true, false)
                    .unwrap()
                    .is_none()
            );
            assert!(
                decoder
                    .decode_piece(&bad[bad.len() - 8..], original.len(), false, true)
                    .is_err()
            );
        }
        let mut decoder = ChunkDecoder::new().unwrap();
        let half = compressed(&original[..original.len() / 2]);
        assert!(
            decoder
                .decode_piece(&half, original.len() - 1, true, false)
                .unwrap()
                .is_none()
        );
        assert!(
            decoder
                .decode_piece(&half, original.len() - 1, false, true)
                .is_err()
        );
    }

    #[test]
    fn every_compressed_byte_boundary_can_suspend_the_same_decoder() {
        let original = b"small compressed input with a checksum";
        let encoded = compressed(original);
        for cut in 0..encoded.len() {
            let mut decoder = ChunkDecoder::new().unwrap();
            assert!(
                decoder
                    .decode_piece(&encoded[..cut], original.len(), true, false)
                    .unwrap()
                    .is_none()
            );
            assert_eq!(
                decoder
                    .decode_piece(&encoded[cut..], original.len(), false, true)
                    .unwrap()
                    .unwrap(),
                original
            );
        }
    }
}

#[cfg(test)]
mod writer_drop_tests {
    use super::*;
    use std::sync::mpsc as std_mpsc;
    use std::time::Duration;

    #[test]
    fn dropping_an_active_writer_cancels_and_closes_without_a_wake_command() {
        let (command_tx, mut command_rx) = mpsc::channel(WRITER_COMMAND_DEPTH);
        let stop = CancellationToken::new();
        let (_outcome_tx, outcome) = watch::channel(None);
        let writer = ImportWriter {
            command_tx,
            stop: stop.clone(),
            outcome,
        };
        let (done_tx, done_rx) = std_mpsc::sync_channel(1);
        let worker = std::thread::spawn(move || {
            done_tx.send(command_rx.blocking_recv()).unwrap();
        });

        drop(writer);

        assert!(stop.is_cancelled());
        assert!(
            done_rx
                .recv_timeout(Duration::from_secs(1))
                .unwrap()
                .is_none()
        );
        worker.join().unwrap();
    }

    #[test]
    fn dropping_a_finished_writer_does_not_cancel_or_queue_a_wake() {
        let (command_tx, mut command_rx) = mpsc::channel(WRITER_COMMAND_DEPTH);
        let stop = CancellationToken::new();
        let complete = TransferComplete {
            entries: 0,
            files: 0,
            directories: 0,
            bytes: 0,
            destination_state: DestinationState::Unchanged,
            committed_roots: Vec::new(),
            warnings: Vec::new(),
        };
        let (_outcome_tx, outcome) = watch::channel(Some(Ok(complete)));
        let writer = ImportWriter {
            command_tx,
            stop: stop.clone(),
            outcome,
        };
        let (done_tx, done_rx) = std_mpsc::sync_channel(1);
        let worker = std::thread::spawn(move || {
            done_tx.send(command_rx.blocking_recv()).unwrap();
        });

        drop(writer);

        assert!(!stop.is_cancelled());
        assert!(
            done_rx
                .recv_timeout(Duration::from_secs(1))
                .unwrap()
                .is_none()
        );
        worker.join().unwrap();
    }
}
