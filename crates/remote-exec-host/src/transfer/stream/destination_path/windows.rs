use std::ffi::OsString;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};

#[derive(Default)]
pub(super) struct EntryNames;

impl EntryNames {
    pub(super) fn existing_name(
        &mut self,
        path: &Path,
        _metadata: &fs::Metadata,
        _resolve_existing_spelling: bool,
    ) -> Result<OsString, crate::error::TransferError> {
        windows_entry_name(path).map_err(|error| super::destination_path_error_at(path, error))
    }

    pub(super) fn remember(&mut self, _path: &Path) -> io::Result<()> {
        Ok(())
    }
}

pub(super) fn same_entry(left: &Path, right: &Path) -> bool {
    left == right
}

pub(in crate::transfer::stream) type RootEntryKey = PathBuf;

pub(in crate::transfer::stream) fn root_entry_key(path: &Path) -> Option<RootEntryKey> {
    windows_entry_name(path)
        .ok()
        .map(|name| path.with_file_name(name))
}

pub(super) fn resolve_spelling(path: &mut PathBuf) -> io::Result<()> {
    if path.file_name().is_some() && fs::symlink_metadata(&*path).is_ok() {
        let name = windows_entry_name(path)?;
        path.set_file_name(name);
    }
    Ok(())
}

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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lookup_preserves_real_spelling_and_rejects_globs() {
        let temp = tempfile::tempdir().unwrap();
        let original = temp.path().join("MixedCase.txt");
        fs::write(&original, b"sentinel").unwrap();
        let mut alias = temp.path().join("mixedcase.txt");
        resolve_spelling(&mut alias).unwrap();
        assert_eq!(alias, original);
        let error = windows_entry_name(&temp.path().join("Mixed*.txt")).unwrap_err();
        assert_eq!(error.kind(), io::ErrorKind::InvalidInput);
        assert_eq!(fs::read(original).unwrap(), b"sentinel");
    }
}
