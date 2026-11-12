//! Streaming import for the yamux transfer protocol.
//!
//! The destination owns root placement, collision checks, and replace cleanup.

use std::collections::BTreeSet;
use std::fs;
use std::io::Write;
use std::path::{Component, Path, PathBuf};

use remote_exec_proto::transfer::{TransferCompression, TransferLimits, TransferOverwrite};
use remote_exec_proto::wire_contract::{
    DestinationState, EntryKind, EntryStart, ImportOpen, Root, RootKind, TransferAccept,
    TransferComplete, TransferMode,
};
use tokio::sync::{mpsc, oneshot};

use crate::{
    error::TransferError,
    sandbox::{SandboxAccess, authorize_path},
};

use super::TransferContext;

use crate::path_authority::{PathAuthority, PathAuthorizationCache};
use crate::transfer::path::host_path;
use crate::transfer::transfer_error_from_sandbox_error;

const WRITER_COMMAND_DEPTH: usize = 4;

pub struct ImportPlan {
    accept: TransferAccept,
    roots: Vec<Root>,
    root_paths: Vec<PathBuf>,
    overwrite: TransferOverwrite,
    create_parent: bool,
    destination_existed: bool,
    compression: TransferCompression,
    limits: TransferLimits,
    sandbox: Option<crate::sandbox::CompiledFilesystemSandbox>,
}

pub enum WriterCommand {
    BeginRoot {
        root_index: u32,
        name: String,
        ack: oneshot::Sender<Result<(), TransferError>>,
    },
    BeginEntry {
        entry: EntryStart,
        ack: oneshot::Sender<Result<(), TransferError>>,
    },
    Data {
        bytes: Vec<u8>,
        ack: oneshot::Sender<Result<(), TransferError>>,
    },
    EndEntry {
        ack: oneshot::Sender<Result<(), TransferError>>,
    },
    Finish {
        ack: oneshot::Sender<Result<TransferComplete, TransferError>>,
    },
    Abort {
        ack: oneshot::Sender<Result<TransferComplete, TransferError>>,
    },
}

pub struct ImportWriter {
    command_tx: mpsc::Sender<WriterCommand>,
}

impl ImportWriter {
    pub async fn begin_root(&self, root_index: u32, name: String) -> Result<(), TransferError> {
        let (ack, rx) = oneshot::channel();
        self.send(WriterCommand::BeginRoot {
            root_index,
            name,
            ack,
        })
        .await?;
        receive(rx).await
    }

    pub async fn begin_entry(&self, entry: EntryStart) -> Result<(), TransferError> {
        let (ack, rx) = oneshot::channel();
        self.send(WriterCommand::BeginEntry { entry, ack }).await?;
        receive(rx).await
    }

    pub async fn write_data(&self, bytes: Vec<u8>) -> Result<(), TransferError> {
        let (ack, rx) = oneshot::channel();
        self.send(WriterCommand::Data { bytes, ack }).await?;
        receive(rx).await
    }

    pub async fn end_entry(&self) -> Result<(), TransferError> {
        let (ack, rx) = oneshot::channel();
        self.send(WriterCommand::EndEntry { ack }).await?;
        receive(rx).await
    }

    pub async fn finish(&self) -> Result<TransferComplete, TransferError> {
        let (ack, rx) = oneshot::channel();
        self.send(WriterCommand::Finish { ack }).await?;
        receive(rx).await
    }

    /// Finalize with a `partial` destination state after a failure.
    pub async fn abort(&self) -> Result<TransferComplete, TransferError> {
        let (ack, rx) = oneshot::channel();
        self.send(WriterCommand::Abort { ack }).await?;
        receive(rx).await
    }

    async fn send(&self, command: WriterCommand) -> Result<(), TransferError> {
        self.command_tx
            .send(command)
            .await
            .map_err(|_| TransferError::internal("transfer import writer stopped"))
    }
}

async fn receive<T>(rx: oneshot::Receiver<Result<T, TransferError>>) -> Result<T, TransferError> {
    rx.await
        .map_err(|_| TransferError::internal("transfer import writer stopped"))?
}

/// Resolve the destination and start the writer task.
///
/// Returns the negotiated [`TransferAccept`] plus a handle for the frame
/// stream.
pub async fn prepare_import(
    context: &TransferContext,
    request: ImportOpen,
) -> Result<(TransferAccept, ImportWriter), TransferError> {
    if request.roots.is_empty() {
        return Err(TransferError::failed("transfer has no source roots"));
    }
    if matches!(request.compression, TransferCompression::Zstd) && !context.supports_compression {
        return Err(TransferError::compression_unsupported(
            "this daemon does not support transfer compression",
        ));
    }
    let resolved = host_path(&request.destination, context.windows_posix_root.as_deref())
        .map_err(|err| TransferError::internal(err.to_string()))?;
    authorize_path(
        context.sandbox.as_ref(),
        SandboxAccess::Write,
        resolved.path(),
    )
    .map_err(|err| {
        transfer_error_from_sandbox_error("transfer destination path", &request.destination, err)
    })?;
    let destination = resolved.into_path_buf();
    let destination_metadata = fs::symlink_metadata(&destination).ok();
    let destination_is_dir = destination_metadata
        .as_ref()
        .map(|metadata| metadata.is_dir())
        .unwrap_or(false);
    let destination_existed = destination_metadata.is_some();

    let (destination_mode, root_paths) = resolve_destination(
        &destination,
        destination_is_dir,
        request.mode,
        &request.roots,
    )?;
    prepare_destination(
        &destination,
        destination_mode,
        destination_existed,
        request.create_parent,
    )?;

    let root_plan = root_plan(&root_paths);
    let resolved_destination = if root_paths.len() == 1 {
        root_paths[0].to_string_lossy().into_owned()
    } else {
        destination.to_string_lossy().into_owned()
    };
    let accept = TransferAccept {
        destination_mode,
        resolved_destination,
        root_plan,
        compression: request.compression,
    };
    let plan = ImportPlan {
        accept: accept.clone(),
        roots: request.roots,
        root_paths,
        overwrite: request.overwrite,
        create_parent: request.create_parent,
        destination_existed,
        compression: request.compression,
        limits: context.limits,
        sandbox: context.sandbox.clone(),
    };
    let (command_tx, command_rx) = mpsc::channel(WRITER_COMMAND_DEPTH);
    let mut writer = Writer::new(plan);
    tokio::task::spawn_blocking(move || writer.run(command_rx));
    Ok((accept, ImportWriter { command_tx }))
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
                return Err(TransferError::failed(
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
                    return Err(TransferError::failed(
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
    mode: TransferMode,
    destination_existed: bool,
    create_parent: bool,
) -> Result<(), TransferError> {
    let parent = destination
        .parent()
        .ok_or_else(|| TransferError::failed("transfer destination has no parent directory"))?;
    let _ = (mode, destination_existed);
    if !parent.as_os_str().is_empty() && !parent.exists() {
        if !create_parent {
            return Err(TransferError::parent_missing(format!(
                "destination parent `{}` does not exist",
                parent.display()
            )));
        }
        fs::create_dir_all(parent).map_err(|err| {
            TransferError::internal(format!(
                "unable to create destination parent `{}`: {err}",
                parent.display()
            ))
        })?;
    }
    Ok(())
}

fn root_plan(root_paths: &[PathBuf]) -> Vec<String> {
    root_paths
        .iter()
        .map(|path| {
            path.file_name()
                .and_then(|name| name.to_str())
                .map(str::to_string)
                .unwrap_or_else(|| path.to_string_lossy().into_owned())
        })
        .collect()
}

fn directory_root_paths(destination: &Path, roots: &[Root]) -> Result<Vec<PathBuf>, TransferError> {
    if roots.iter().any(|root| root.kind == RootKind::Multiple) {
        return Err(TransferError::failed(
            "multiple sources must be expanded before the import",
        ));
    }
    let mut seen = BTreeSet::new();
    let mut paths = Vec::with_capacity(roots.len());
    for root in roots {
        let name = root.name.trim_end_matches(['/', '\\']);
        if name.is_empty()
            || name == "."
            || name == ".."
            || name.contains('/')
            || name.contains('\\')
        {
            return Err(TransferError::failed(format!(
                "source root name `{}` is not a valid destination name",
                root.name
            )));
        }
        if !seen.insert(destination_name_key(name)) {
            return Err(TransferError::destination_exists(format!(
                "duplicate transfer source root `{name}`"
            )));
        }
        paths.push(destination.join(name));
    }
    Ok(paths)
}

#[cfg(windows)]
fn destination_name_key(value: &str) -> String {
    value.to_lowercase()
}

#[cfg(not(windows))]
fn destination_name_key(value: &str) -> String {
    value.to_string()
}

struct Writer {
    plan: ImportPlan,
    current: Option<CurrentEntry>,
    written: Vec<BTreeSet<String>>,
    roots_started: Vec<bool>,
    entries: u64,
    files: u64,
    directories: u64,
    bytes: u64,
    committed_roots: Vec<String>,
    current_root: Option<usize>,
    entry_open: bool,
    auth_cache: PathAuthorizationCache,
}

struct CurrentEntry {
    rel_path: String,
    path: PathBuf,
    size: u64,
    written: u64,
    file: fs::File,
    mode: Option<u32>,
}

impl Writer {
    fn new(plan: ImportPlan) -> Self {
        let root_count = plan.root_paths.len();
        Self {
            plan,
            current: None,
            written: vec![BTreeSet::new(); root_count],
            roots_started: vec![false; root_count],
            entries: 0,
            files: 0,
            directories: 0,
            bytes: 0,
            committed_roots: Vec::new(),
            current_root: None,
            entry_open: false,
            auth_cache: PathAuthorizationCache::default(),
        }
    }

    fn run(&mut self, mut rx: mpsc::Receiver<WriterCommand>) {
        while let Some(command) = rx.blocking_recv() {
            match command {
                WriterCommand::BeginRoot {
                    root_index,
                    name,
                    ack,
                } => {
                    let _ = ack.send(self.begin_root(root_index, &name));
                }
                WriterCommand::BeginEntry { entry, ack } => {
                    let _ = ack.send(self.begin_entry(entry));
                }
                WriterCommand::Data { bytes, ack } => {
                    let _ = ack.send(self.write_data(&bytes));
                }
                WriterCommand::EndEntry { ack } => {
                    let _ = ack.send(self.end_entry());
                }
                WriterCommand::Finish { ack } => {
                    let _ = ack.send(self.finish());
                    return;
                }
                WriterCommand::Abort { ack } => {
                    let _ = ack.send(Ok(self.abort()));
                    return;
                }
            }
        }
    }

    fn begin_root(&mut self, root_index: u32, name: &str) -> Result<(), TransferError> {
        let index = root_index as usize;
        if index >= self.plan.root_paths.len() {
            return Err(TransferError::failed("transfer referenced an unknown root"));
        }
        if self.roots_started[index] {
            return Err(TransferError::failed("transfer root started twice"));
        }
        if self.plan.accept.root_plan.get(index).map(String::as_str) != Some(name) {
            return Err(TransferError::failed(
                "transfer root name does not match the plan",
            ));
        }
        self.commit_current_root();
        self.roots_started[index] = true;
        self.current_root = Some(index);
        Ok(())
    }

    fn begin_entry(&mut self, entry: EntryStart) -> Result<(), TransferError> {
        if self.current.is_some() {
            return Err(TransferError::failed("transfer entry already open"));
        }
        let index = entry.root_index as usize;
        if index >= self.plan.root_paths.len() || !self.roots_started[index] {
            return Err(TransferError::failed(
                "transfer entry referenced an unknown root",
            ));
        }
        if entry.size > self.plan.limits.max_entry_bytes {
            return Err(TransferError::limit_exceeded(
                "transfer entry exceeds transfer_limits.max_entry_bytes",
            ));
        }
        let rel = safe_relative_path(&entry.rel_path)?;
        let root = &self.plan.root_paths[index];
        let path = if rel.as_os_str().is_empty() {
            root.clone()
        } else {
            root.join(&rel)
        };
        self.authorize_destination_path(&path)?;
        if !self.written[index].insert(path_key(&rel)) {
            return Err(TransferError::destination_exists(format!(
                "duplicate transfer entry `{}`",
                entry.rel_path
            )));
        }
        self.ensure_parent(&path)?;
        self.entry_open = true;

        match entry.kind {
            EntryKind::Directory => {
                self.directories += 1;
                if path.exists() && !path.is_dir() {
                    if self.plan.overwrite != TransferOverwrite::Replace {
                        return self.collision(&path);
                    }
                    remove_existing(&path)?;
                }
                fs::create_dir_all(&path).map_err(|err| {
                    TransferError::internal(format!(
                        "unable to create destination directory `{}`: {err}",
                        path.display()
                    ))
                })?;
                set_path_mode(&path, entry.mode)?;
            }
            EntryKind::File => {
                self.files += 1;
                if path.exists() {
                    if path.is_dir() {
                        if self.plan.overwrite != TransferOverwrite::Replace {
                            return self.collision(&path);
                        }
                        remove_existing(&path)?;
                    } else if self.plan.overwrite == TransferOverwrite::Fail {
                        return Err(TransferError::destination_exists(format!(
                            "destination entry `{}` already exists",
                            path.display()
                        )));
                    }
                }
                let file = fs::File::create(&path).map_err(|err| {
                    TransferError::internal(format!(
                        "unable to create destination file `{}`: {err}",
                        path.display()
                    ))
                })?;
                self.current = Some(CurrentEntry {
                    rel_path: entry.rel_path,
                    path,
                    size: entry.size,
                    written: 0,
                    file,
                    mode: entry.mode,
                });
            }
            EntryKind::Symlink => {
                let target = entry
                    .symlink_target
                    .ok_or_else(|| TransferError::failed("symlink entry is missing a target"))?;
                if path.exists() {
                    if self.plan.overwrite == TransferOverwrite::Fail {
                        return Err(TransferError::destination_exists(format!(
                            "destination entry `{}` already exists",
                            path.display()
                        )));
                    }
                    remove_existing(&path)?;
                }
                create_symlink(&target, &path)?;
                self.files += 1;
            }
        }
        self.entries += 1;
        Ok(())
    }

    fn authorize_destination_path(&mut self, path: &Path) -> Result<(), TransferError> {
        let Some(sandbox) = self.plan.sandbox.as_ref() else {
            return Ok(());
        };
        let authority = PathAuthority::for_sandbox(Some(sandbox));
        let raw = path.to_string_lossy();
        authority
            .resolve_cached_from(
                &mut self.auth_cache,
                Path::new(""),
                &raw,
                SandboxAccess::Write,
            )
            .map(|_| ())
            .map_err(|err| {
                transfer_error_from_sandbox_error("transfer destination path", &raw, err)
            })
    }

    fn write_data(&mut self, bytes: &[u8]) -> Result<(), TransferError> {
        let data = match self.plan.compression {
            TransferCompression::None => bytes.to_vec(),
            TransferCompression::Zstd => zstd::stream::decode_all(bytes).map_err(|error| {
                TransferError::failed(format!("transfer decompression failed: {error}"))
            })?,
        };
        let Some(current) = self.current.as_mut() else {
            return Err(TransferError::failed(
                "transfer data arrived without an entry",
            ));
        };
        if current.written + data.len() as u64 > current.size {
            return Err(TransferError::failed(
                "transfer entry received more bytes than declared",
            ));
        }
        if self.bytes + data.len() as u64 > self.plan.limits.max_archive_bytes {
            return Err(TransferError::limit_exceeded(
                "transfer exceeds transfer_limits.max_archive_bytes",
            ));
        }
        current.file.write_all(&data).map_err(|err| {
            TransferError::internal(format!(
                "unable to write destination file `{}`: {err}",
                current.path.display()
            ))
        })?;
        current.written += data.len() as u64;
        self.bytes += data.len() as u64;
        Ok(())
    }

    fn end_entry(&mut self) -> Result<(), TransferError> {
        if !self.entry_open {
            return Err(TransferError::failed(
                "transfer entry ended without starting",
            ));
        }
        self.entry_open = false;
        let Some(mut current) = self.current.take() else {
            return Ok(());
        };
        if current.written != current.size {
            return Err(TransferError::failed(format!(
                "transfer entry `{}` ended at {} bytes but declared {}",
                current.rel_path, current.written, current.size
            )));
        }
        current.file.flush().map_err(|err| {
            TransferError::internal(format!(
                "unable to flush destination file `{}`: {err}",
                current.path.display()
            ))
        })?;
        set_path_mode(&current.path, current.mode)
    }

    fn finish(&mut self) -> Result<TransferComplete, TransferError> {
        if self.current.is_some() || self.entry_open {
            return Err(TransferError::failed("transfer ended during an open entry"));
        }
        self.commit_current_root();
        for index in 0..self.plan.root_paths.len() {
            if !self.roots_started[index] {
                continue;
            }
            if self.plan.overwrite == TransferOverwrite::Replace {
                remove_unwritten(&self.plan.root_paths[index], &self.written[index])?;
            }
        }
        let destination_state = if !self.plan.destination_existed {
            DestinationState::Created
        } else if self.plan.overwrite == TransferOverwrite::Replace {
            DestinationState::Replaced
        } else {
            DestinationState::Merged
        };
        let directories = self.directories + u64::from(self.plan.root_paths.len() > 1);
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

    fn commit_current_root(&mut self) {
        if let Some(index) = self.current_root.take() {
            self.committed_roots.push(
                self.plan
                    .roots
                    .get(index)
                    .map(|root| root.name.clone())
                    .unwrap_or_default(),
            );
        }
    }

    fn abort(&mut self) -> TransferComplete {
        let directories = self.directories + u64::from(self.plan.root_paths.len() > 1);
        TransferComplete {
            entries: self.entries,
            files: self.files,
            directories,
            bytes: self.bytes,
            destination_state: DestinationState::Partial,
            committed_roots: std::mem::take(&mut self.committed_roots),
            warnings: Vec::new(),
        }
    }

    fn ensure_parent(&self, path: &Path) -> Result<(), TransferError> {
        let Some(parent) = path.parent() else {
            return Ok(());
        };
        if parent.as_os_str().is_empty() || parent.exists() {
            return Ok(());
        }
        let _ = self.plan.create_parent;
        fs::create_dir_all(parent).map_err(|err| {
            TransferError::internal(format!(
                "unable to create destination parent `{}`: {err}",
                parent.display()
            ))
        })
    }

    fn collision(&self, path: &Path) -> Result<(), TransferError> {
        Err(TransferError::destination_exists(format!(
            "destination entry `{}` conflicts with an existing entry",
            path.display()
        )))
    }
}

fn path_key(path: &Path) -> String {
    path.components()
        .filter_map(|component| match component {
            Component::Normal(value) => Some(value.to_string_lossy().into_owned()),
            _ => None,
        })
        .collect::<Vec<_>>()
        .join("/")
}

fn safe_relative_path(value: &str) -> Result<PathBuf, TransferError> {
    if value.is_empty() {
        return Ok(PathBuf::new());
    }
    let path = Path::new(value);
    if path.is_absolute() {
        return Err(TransferError::failed(
            "transfer entry path must be relative",
        ));
    }
    let mut safe = PathBuf::new();
    for component in path.components() {
        match component {
            Component::Normal(value) => safe.push(value),
            Component::CurDir => {}
            Component::ParentDir | Component::RootDir | Component::Prefix(_) => {
                return Err(TransferError::failed(
                    "transfer entry path escapes its root",
                ));
            }
        }
    }
    Ok(safe)
}

fn remove_existing(path: &Path) -> Result<(), TransferError> {
    if path.is_dir() {
        fs::remove_dir_all(path).map_err(|err| {
            TransferError::internal(format!(
                "unable to remove destination directory `{}`: {err}",
                path.display()
            ))
        })
    } else {
        fs::remove_file(path).map_err(|err| {
            TransferError::internal(format!(
                "unable to remove destination entry `{}`: {err}",
                path.display()
            ))
        })
    }
}

fn remove_unwritten(root: &Path, written: &BTreeSet<String>) -> Result<(), TransferError> {
    let metadata = match fs::symlink_metadata(root) {
        Ok(metadata) => metadata,
        Err(err) if err.kind() == std::io::ErrorKind::NotFound => return Ok(()),
        Err(err) => return Err(TransferError::internal(err.to_string())),
    };
    if !metadata.is_dir() {
        return Ok(());
    }
    remove_unwritten_children(root, root, written)
}

fn remove_unwritten_children(
    root: &Path,
    directory: &Path,
    written: &BTreeSet<String>,
) -> Result<(), TransferError> {
    let entries = fs::read_dir(directory).map_err(|err| {
        TransferError::internal(format!(
            "unable to inspect destination directory `{}`: {err}",
            directory.display()
        ))
    })?;
    for entry in entries {
        let entry = entry.map_err(|err| TransferError::internal(err.to_string()))?;
        let path = entry.path();
        let rel = path
            .strip_prefix(root)
            .map_err(|_| TransferError::internal("destination entry escaped its root"))?;
        if !written.contains(&path_key(rel)) {
            remove_existing(&path)?;
            continue;
        }
        let metadata =
            fs::symlink_metadata(&path).map_err(|err| TransferError::internal(err.to_string()))?;
        if metadata.is_dir() {
            remove_unwritten_children(root, &path, written)?;
        }
    }
    Ok(())
}

#[cfg(unix)]
fn set_path_mode(path: &Path, mode: Option<u32>) -> Result<(), TransferError> {
    use std::os::unix::fs::PermissionsExt;
    if let Some(mode) = mode {
        fs::set_permissions(path, fs::Permissions::from_mode(mode & 0o7777)).map_err(|err| {
            TransferError::internal(format!(
                "unable to set destination permissions `{}`: {err}",
                path.display()
            ))
        })?;
    }
    Ok(())
}

#[cfg(not(unix))]
fn set_path_mode(_path: &Path, _mode: Option<u32>) -> Result<(), TransferError> {
    Ok(())
}

#[cfg(unix)]
fn create_symlink(target: &str, path: &Path) -> Result<(), TransferError> {
    std::os::unix::fs::symlink(target, path).map_err(|err| {
        TransferError::internal(format!(
            "unable to create destination symlink `{}`: {err}",
            path.display()
        ))
    })
}

#[cfg(not(unix))]
fn create_symlink(_target: &str, path: &Path) -> Result<(), TransferError> {
    Err(TransferError::destination_unsupported(format!(
        "destination symlink `{}` is not supported on this host",
        path.display()
    )))
}
