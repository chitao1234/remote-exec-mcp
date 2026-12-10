//! Native entry spelling and root locations for streaming placement.

use std::fs;
use std::io;
use std::path::{Component, Path, PathBuf};

use remote_exec_proto::id_tlv::extensions::ExtensionValue;

use crate::error::TransferError;

#[cfg(unix)]
#[path = "destination_path/unix.rs"]
mod native;
#[cfg(windows)]
#[path = "destination_path/windows.rs"]
mod native;

pub(super) use native::{RootEntryKey, root_entry_key};

#[derive(Default)]
pub(super) struct DestinationPaths {
    names: native::EntryNames,
}

impl DestinationPaths {
    pub(super) fn entry(
        &mut self,
        root: &Path,
        relative: &Path,
        resolve_existing_spelling: bool,
    ) -> Result<PathBuf, TransferError> {
        let mut path = root.to_path_buf();
        if !relative.as_os_str().is_empty()
            && fs::symlink_metadata(root).is_ok_and(|m| m.file_type().is_symlink())
        {
            return Err(
                TransferError::invalid_sequence("destination root is still a symlink").with_fact(
                    "path",
                    ExtensionValue::string(crate::host_path::display_path(root)),
                ),
            );
        }
        let components: Vec<_> = relative.components().collect();
        for (index, component) in components.iter().enumerate() {
            let Component::Normal(name) = component else {
                continue;
            };
            let candidate = path.join(name);
            match fs::symlink_metadata(&candidate) {
                Ok(metadata) => {
                    if index + 1 < components.len() && metadata.file_type().is_symlink() {
                        return Err(TransferError::invalid_sequence(
                            "destination parent is a symlink",
                        )
                        .with_fact(
                            "path",
                            ExtensionValue::string(crate::host_path::display_path(&candidate)),
                        ));
                    }
                    path.push(self.names.existing_name(
                        &candidate,
                        &metadata,
                        resolve_existing_spelling,
                    )?);
                }
                Err(error) if error.kind() == io::ErrorKind::NotFound => path.push(name),
                Err(error) => return Err(destination_path_error_at(&candidate, error)),
            }
        }
        Ok(path)
    }

    pub(super) fn remember(&mut self, path: &Path) -> io::Result<()> {
        self.names.remember(path)
    }
}

pub(super) fn destination_path_error(error: io::Error) -> TransferError {
    let failure = match error.kind() {
        io::ErrorKind::AlreadyExists => TransferError::destination_exists(""),
        io::ErrorKind::InvalidInput => TransferError::invalid_sequence(""),
        io::ErrorKind::PermissionDenied => TransferError::new(
            remote_exec_proto::rpc::RpcErrorCode::FilePermissionDenied,
            "",
        ),
        _ => TransferError::internal(""),
    };
    failure
        .with_io(error)
        .with_fact("phase", ExtensionValue::string("destination_io"))
}

pub(super) fn destination_path_error_at(path: &Path, error: io::Error) -> TransferError {
    destination_path_error(error).with_fact(
        "path",
        ExtensionValue::string(crate::host_path::display_path(path)),
    )
}

/// Follow existing parents before processing `..`; a leaf symlink can remain
/// an entry because import replaces that entry rather than its referent.
pub(super) fn root_location(path: &Path, follow_leaf: bool) -> io::Result<PathBuf> {
    let components: Vec<_> = path.components().collect();
    let mut resolved = PathBuf::new();
    for (index, component) in components.iter().enumerate() {
        match component {
            Component::Prefix(_) | Component::RootDir => resolved.push(component.as_os_str()),
            Component::CurDir => {}
            Component::ParentDir => {
                resolved.pop();
            }
            Component::Normal(name) => {
                resolved.push(name);
                let leaf = index + 1 == components.len();
                let follow = !leaf
                    || follow_leaf
                    || fs::symlink_metadata(&resolved).is_ok_and(|m| !m.file_type().is_symlink());
                if follow {
                    match fs::canonicalize(&resolved) {
                        Ok(path) => resolved = path,
                        Err(error) if error.kind() == io::ErrorKind::NotFound => {}
                        Err(error) => return Err(error),
                    }
                }
                #[cfg(windows)]
                native::resolve_spelling(&mut resolved)?;
            }
        }
    }
    Ok(resolved)
}

pub(super) fn overlap(left: &Path, right: &Path) -> bool {
    if left.starts_with(right) || right.starts_with(left) {
        return true;
    }
    // Native identities also cover case-folding POSIX filesystems and cheap
    // root-level hardlink aliases, without scanning descendants.
    left.ancestors()
        .any(|ancestor| native::same_entry(ancestor, right))
        || right
            .ancestors()
            .any(|ancestor| native::same_entry(left, ancestor))
}
