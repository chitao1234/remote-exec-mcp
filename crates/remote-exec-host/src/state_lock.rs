//! Process-lifetime state-directory locking and small atomic state writes.

use std::fs::File;
use std::io;
use std::path::Path;

use anyhow::{Context, bail};
use fs2::FileExt;

/// Exclusive process-lifetime lock for one state directory. The OS releases
/// the lock automatically if the process exits or crashes.
#[derive(Debug)]
pub struct StateLock {
    _file: File,
}

impl StateLock {
    pub fn acquire(state_dir: &Path) -> anyhow::Result<Self> {
        Self::acquire_named(state_dir, "state.lock")
    }

    pub(crate) fn acquire_named(state_dir: &Path, name: &str) -> anyhow::Result<Self> {
        std::fs::create_dir_all(state_dir)
            .with_context(|| format!("creating state directory `{}`", state_dir.display()))?;
        let path = state_dir.join(name);
        let file = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .open(&path)
            .with_context(|| format!("opening state lock `{}`", path.display()))?;
        match file.try_lock_exclusive() {
            Ok(()) => Ok(Self { _file: file }),
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => {
                bail!(
                    "state directory `{}` is already in use by another process",
                    state_dir.display()
                );
            }
            Err(error) => Err(error)
                .with_context(|| format!("locking state directory `{}`", state_dir.display())),
        }
    }
}

impl Drop for StateLock {
    fn drop(&mut self) {
        // flock locks belong to the open-file description. A child between
        // fork and exec can still hold a duplicate after this process closes
        // its descriptor, so release the owner's lock explicitly first.
        let _ = FileExt::unlock(&self._file);
    }
}

/// Replace `path` atomically without fsync. A process crash cannot expose a
/// partially written file; a machine crash may lose the latest replacement.
pub fn write_atomic(path: &Path, bytes: &[u8]) -> io::Result<()> {
    if let Some(parent) = path.parent() {
        std::fs::create_dir_all(parent)?;
    }
    let file_name = path
        .file_name()
        .and_then(|name| name.to_str())
        .unwrap_or("state");
    let temp = path.with_file_name(format!(
        ".{file_name}.{}.{}.tmp",
        std::process::id(),
        next_sequence()
    ));
    std::fs::write(&temp, bytes)?;
    if let Err(error) = std::fs::rename(&temp, path) {
        let _ = std::fs::remove_file(&temp);
        return Err(error);
    }
    Ok(())
}

fn next_sequence() -> u64 {
    use std::sync::atomic::{AtomicU64, Ordering};
    static SEQUENCE: AtomicU64 = AtomicU64::new(1);
    SEQUENCE.fetch_add(1, Ordering::Relaxed)
}

#[cfg(test)]
mod tests {
    use super::{StateLock, write_atomic};

    #[test]
    fn second_lock_fails_and_releases_on_drop() {
        let dir = tempfile::tempdir().unwrap();
        let first = StateLock::acquire(dir.path()).unwrap();
        assert!(StateLock::acquire(dir.path()).is_err());
        drop(first);
        StateLock::acquire(dir.path()).unwrap();
    }

    #[test]
    fn dropping_owner_releases_lock_even_if_a_descriptor_was_inherited() {
        let dir = tempfile::tempdir().unwrap();
        let owner = StateLock::acquire(dir.path()).unwrap();
        // A forked child can temporarily share this open-file description
        // before exec closes CLOEXEC descriptors. Duplication reproduces the
        // same lock lifetime without scheduling a child process.
        let inherited = owner._file.try_clone().unwrap();
        drop(owner);
        let replacement = StateLock::acquire(dir.path()).unwrap();
        drop(replacement);
        drop(inherited);
    }

    #[test]
    fn atomic_write_replaces_without_partial_files() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("state.json");
        write_atomic(&path, b"first").unwrap();
        write_atomic(&path, b"second").unwrap();
        assert_eq!(std::fs::read(&path).unwrap(), b"second");
        let leftovers = std::fs::read_dir(dir.path())
            .unwrap()
            .filter_map(Result::ok)
            .filter(|entry| entry.file_name().to_string_lossy().contains(".tmp"))
            .count();
        assert_eq!(leftovers, 0);
    }
}
