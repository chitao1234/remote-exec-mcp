//! Native entry spelling and root locations for streaming placement.

use std::ffi::OsString;
use std::fs;
use std::io;
use std::path::{Component, Path, PathBuf};

#[cfg(unix)]
use std::collections::HashMap;
#[cfg(unix)]
use std::os::unix::fs::MetadataExt;

#[derive(Default)]
pub(super) struct DestinationPaths {
    // Enumerate a POSIX parent at most once, including on case-folding mounts.
    // Multiple names for one inode remain distinct; ambiguous hardlink aliases
    // are rejected rather than guessed.
    #[cfg(unix)]
    directories: HashMap<PathBuf, HashMap<(u64, u64), Vec<OsString>>>,
    #[cfg(unix)]
    cached_entries: u64,
}

impl DestinationPaths {
    pub(super) fn entry(
        &mut self,
        root: &Path,
        relative: &Path,
        metadata_limit: u64,
    ) -> io::Result<PathBuf> {
        let mut path = root.to_path_buf();
        if !relative.as_os_str().is_empty()
            && fs::symlink_metadata(root).is_ok_and(|m| m.file_type().is_symlink())
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "destination root is still a symlink",
            ));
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
                        return Err(io::Error::new(
                            io::ErrorKind::InvalidInput,
                            "destination parent is a symlink",
                        ));
                    }
                    path.push(self.existing_name(&candidate, &metadata, metadata_limit)?);
                }
                Err(error) if error.kind() == io::ErrorKind::NotFound => path.push(name),
                Err(error) => return Err(error),
            }
        }
        Ok(path)
    }

    #[cfg(unix)]
    fn existing_name(
        &mut self,
        path: &Path,
        metadata: &fs::Metadata,
        metadata_limit: u64,
    ) -> io::Result<OsString> {
        let parent = path
            .parent()
            .ok_or_else(|| io::Error::other("entry has no parent"))?;
        let name = path
            .file_name()
            .ok_or_else(|| io::Error::other("entry has no name"))?;
        if !self.directories.contains_key(parent) {
            let mut names: HashMap<_, Vec<_>> = HashMap::new();
            for entry in fs::read_dir(parent)? {
                let entry = entry?;
                self.cached_entries = self.cached_entries.checked_add(1).ok_or_else(|| {
                    io::Error::new(
                        io::ErrorKind::OutOfMemory,
                        "transfer metadata count overflow",
                    )
                })?;
                if self.cached_entries > metadata_limit {
                    return Err(io::Error::new(
                        io::ErrorKind::OutOfMemory,
                        "destination name metadata exceeds transfer_limits.max_entries",
                    ));
                }
                let info = match fs::symlink_metadata(entry.path()) {
                    Ok(info) => info,
                    // Siblings can disappear during a normal parallel copy.
                    Err(error) if error.kind() == io::ErrorKind::NotFound => continue,
                    Err(error) => return Err(error),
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
                Err(error) => return Err(error),
            };
            if info.dev() == metadata.dev() && info.ino() == metadata.ino() {
                if actual.is_some() {
                    return Err(io::Error::new(
                        io::ErrorKind::AlreadyExists,
                        "ambiguous destination entry aliases",
                    ));
                }
                actual = Some(candidate.clone());
            }
        }
        Ok(actual.unwrap_or_else(|| name.to_os_string()))
    }

    #[cfg(windows)]
    fn existing_name(
        &mut self,
        path: &Path,
        _metadata: &fs::Metadata,
        _metadata_limit: u64,
    ) -> io::Result<OsString> {
        windows_entry_name(path)
    }

    pub(super) fn remember(&mut self, path: &Path) -> io::Result<()> {
        #[cfg(unix)]
        if let (Some(parent), Some(name)) = (path.parent(), path.file_name()) {
            if let Some(entries) = self.directories.get_mut(parent) {
                let info = fs::symlink_metadata(path)?;
                let names = entries.entry((info.dev(), info.ino())).or_default();
                if !names.iter().any(|existing| existing == name) {
                    names.push(name.to_os_string());
                }
            }
        }
        #[cfg(windows)]
        let _ = path;
        Ok(())
    }
}

#[cfg(windows)]
fn windows_entry_name(path: &Path) -> io::Result<OsString> {
    use std::os::windows::ffi::{OsStrExt, OsStringExt};
    use windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE;
    use windows_sys::Win32::Storage::FileSystem::{FindClose, FindFirstFileW, WIN32_FIND_DATAW};
    let mut wide: Vec<u16> = path.as_os_str().encode_wide().collect();
    if path
        .file_name()
        .is_some_and(|name| name.encode_wide().any(|c| c == 42 || c == 63))
    {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "destination name contains a wildcard",
        ));
    }
    wide.push(0);
    let mut data: WIN32_FIND_DATAW = unsafe { std::mem::zeroed() };
    let handle = unsafe { FindFirstFileW(wide.as_ptr(), &mut data) };
    if handle == INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    unsafe {
        FindClose(handle);
    }
    let end = data
        .cFileName
        .iter()
        .position(|c| *c == 0)
        .unwrap_or(data.cFileName.len());
    Ok(OsString::from_wide(&data.cFileName[..end]))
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
                if resolved.file_name().is_some() && fs::symlink_metadata(&resolved).is_ok() {
                    let name = windows_entry_name(&resolved)?;
                    resolved.set_file_name(name);
                }
            }
        }
    }
    Ok(resolved)
}

pub(super) fn same_entry(left: &Path, right: &Path) -> bool {
    #[cfg(unix)]
    if let (Ok(left), Ok(right)) = (fs::symlink_metadata(left), fs::symlink_metadata(right)) {
        return left.dev() == right.dev() && left.ino() == right.ino();
    }
    left == right
}

pub(super) fn overlap(left: &Path, right: &Path) -> bool {
    if left.starts_with(right) || right.starts_with(left) {
        return true;
    }
    // Native identities also cover case-folding POSIX filesystems and cheap
    // root-level hardlink aliases, without scanning descendants.
    left.ancestors().any(|ancestor| same_entry(ancestor, right))
        || right.ancestors().any(|ancestor| same_entry(left, ancestor))
}
