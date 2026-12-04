use std::collections::HashMap;
use std::ffi::OsString;
use std::fs;
use std::io;
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};

use remote_exec_proto::id_tlv::extensions::ExtensionValue;

use crate::error::TransferError;

#[derive(Default)]
pub(super) struct EntryNames {
    // Enumerate a POSIX parent at most once, including on case-folding mounts.
    // Multiple names for one inode remain distinct; ambiguous hardlink aliases
    // are rejected rather than guessed.
    directories: HashMap<PathBuf, HashMap<(u64, u64), Vec<OsString>>>,
    cached_entries: u64,
}

impl EntryNames {
    pub(super) fn existing_name(
        &mut self,
        path: &Path,
        metadata: &fs::Metadata,
        metadata_limit: u64,
    ) -> Result<OsString, TransferError> {
        let parent = path.parent().ok_or_else(|| {
            TransferError::internal("").with_fact(
                "path",
                ExtensionValue::string(crate::host_path::display_path(path)),
            )
        })?;
        let name = path.file_name().ok_or_else(|| {
            TransferError::internal("").with_fact(
                "path",
                ExtensionValue::string(crate::host_path::display_path(path)),
            )
        })?;
        if !self.directories.contains_key(parent) {
            let mut names: HashMap<_, Vec<_>> = HashMap::new();
            for entry in fs::read_dir(parent)
                .map_err(|error| super::destination_path_error_at(parent, error))?
            {
                let entry =
                    entry.map_err(|error| super::destination_path_error_at(parent, error))?;
                self.cached_entries = self.cached_entries.checked_add(1).ok_or_else(|| {
                    TransferError::internal("")
                        .with_context("transfer metadata count overflow")
                        .with_fact(
                            "path",
                            ExtensionValue::string(crate::host_path::display_path(parent)),
                        )
                })?;
                if self.cached_entries > metadata_limit {
                    return Err(TransferError::limit("max_entries").with_fact(
                        "path",
                        ExtensionValue::string(crate::host_path::display_path(parent)),
                    ));
                }
                let info = match fs::symlink_metadata(entry.path()) {
                    Ok(info) => info,
                    // Siblings can disappear during a normal parallel copy.
                    Err(error) if error.kind() == io::ErrorKind::NotFound => continue,
                    Err(error) => {
                        return Err(super::destination_path_error_at(&entry.path(), error));
                    }
                };
                names
                    .entry((info.dev(), info.ino()))
                    .or_default()
                    .push(entry.file_name());
            }
            self.directories.insert(parent.to_path_buf(), names);
        }
        let names = self
            .directories
            .get(parent)
            .and_then(|entries| entries.get(&(metadata.dev(), metadata.ino())));
        let Some(names) = names else {
            return Ok(name.to_os_string());
        };
        if names.iter().any(|candidate| candidate == name) {
            return Ok(name.to_os_string());
        }
        let mut actual = None;
        for candidate in names {
            let info = match fs::symlink_metadata(parent.join(candidate)) {
                Ok(info) => info,
                Err(error) if error.kind() == io::ErrorKind::NotFound => continue,
                Err(error) => {
                    return Err(super::destination_path_error_at(
                        &parent.join(candidate),
                        error,
                    ));
                }
            };
            if info.dev() == metadata.dev() && info.ino() == metadata.ino() {
                if actual.is_some() {
                    return Err(TransferError::destination_exists(
                        "ambiguous destination entry aliases",
                    )
                    .with_fact(
                        "path",
                        ExtensionValue::string(crate::host_path::display_path(path)),
                    ));
                }
                actual = Some(candidate.clone());
            }
        }
        Ok(actual.unwrap_or_else(|| name.to_os_string()))
    }

    pub(super) fn remember(&mut self, path: &Path) -> io::Result<()> {
        if let (Some(parent), Some(name)) = (path.parent(), path.file_name()) {
            if let Some(entries) = self.directories.get_mut(parent) {
                let info = fs::symlink_metadata(path)?;
                let names = entries.entry((info.dev(), info.ino())).or_default();
                if !names.iter().any(|existing| existing == name) {
                    names.push(name.to_os_string());
                }
            }
        }
        Ok(())
    }
}

pub(super) fn same_entry(left: &Path, right: &Path) -> bool {
    if let (Ok(left), Ok(right)) = (fs::symlink_metadata(left), fs::symlink_metadata(right)) {
        return left.dev() == right.dev() && left.ino() == right.ino();
    }
    left == right
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn exact_name_wins_but_an_alias_with_two_live_hardlinks_is_ambiguous() {
        let temp = tempfile::tempdir().unwrap();
        let original = temp.path().join("original");
        let hardlink = temp.path().join("hardlink");
        let alias = temp.path().join("ORIGINAL");
        fs::write(&original, b"contents").unwrap();
        fs::hard_link(&original, &hardlink).unwrap();
        let metadata = fs::symlink_metadata(&original).unwrap();
        let mut names = EntryNames::default();
        for (path, expected) in [(&original, "original"), (&hardlink, "hardlink")] {
            assert_eq!(names.existing_name(path, &metadata, 2).unwrap(), expected);
        }

        // On a case-folding mount the lookup of "ORIGINAL" can yield this
        // metadata while the directory listing contains two names for the inode.
        let error = names.existing_name(&alias, &metadata, 2).unwrap_err();
        let error: crate::error::HostRpcError = error.into();
        assert_eq!(error.code.as_str(), "transfer_destination_exists");
        assert!(
            error
                .message
                .contains("ambiguous destination entry aliases")
        );
        assert_eq!(
            error.details.get("path").and_then(|value| value.as_str()),
            Some(alias.to_string_lossy().as_ref())
        );

        fs::remove_file(hardlink).unwrap();
        assert_eq!(
            names.existing_name(&alias, &metadata, 2).unwrap(),
            "original"
        );
        assert_eq!(fs::read(original).unwrap(), b"contents");
    }
}
