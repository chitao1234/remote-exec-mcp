//! Stable daemon identity persisted outside exec/transcript storage.

use std::path::{Path, PathBuf};

use anyhow::{Context, bail};
use serde::{Deserialize, Serialize};

const IDENTITY_FILE: &str = "identity.json";
const LOCK_FILE: &str = "identity.lock";
const IDENTITY_VERSION: u32 = 1;

#[derive(Debug, Serialize, Deserialize)]
struct StoredIdentity {
    version: u32,
    daemon_id: String,
}

struct IdentityLock {
    path: PathBuf,
}

impl IdentityLock {
    fn acquire(state_dir: &Path) -> anyhow::Result<Self> {
        let path = state_dir.join(LOCK_FILE);
        match std::fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&path)
        {
            Ok(mut file) => {
                use std::io::Write;
                let _ = writeln!(file, "{}", std::process::id());
                Ok(Self { path })
            }
            Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => {
                bail!(
                    "daemon state directory `{}` is locked by another process",
                    state_dir.display()
                );
            }
            Err(error) => Err(error)
                .with_context(|| format!("creating daemon identity lock `{}`", path.display())),
        }
    }
}

impl Drop for IdentityLock {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.path);
    }
}

pub fn load_or_initialize(
    configured_daemon_id: Option<&str>,
    state_dir: &Path,
) -> anyhow::Result<String> {
    std::fs::create_dir_all(state_dir)
        .with_context(|| format!("creating daemon state directory `{}`", state_dir.display()))?;
    let _lock = IdentityLock::acquire(state_dir)?;
    let path = state_dir.join(IDENTITY_FILE);

    match std::fs::read(&path) {
        Ok(bytes) => {
            let stored: StoredIdentity = serde_json::from_slice(&bytes)
                .with_context(|| format!("parsing daemon identity `{}`", path.display()))?;
            if stored.version != IDENTITY_VERSION {
                bail!(
                    "unsupported daemon identity version {} in `{}`",
                    stored.version,
                    path.display()
                );
            }
            if stored.daemon_id.is_empty() {
                bail!("daemon identity `{}` has an empty id", path.display());
            }
            if let Some(configured) = configured_daemon_id {
                if !configured.is_empty() && configured != stored.daemon_id {
                    bail!(
                        "configured daemon_id `{configured}` does not match persisted daemon identity `{}`",
                        stored.daemon_id
                    );
                }
            }
            Ok(stored.daemon_id)
        }
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
            ensure_initializable(state_dir, &path)?;
            let daemon_id = match configured_daemon_id {
                Some(value) if !value.is_empty() => value.to_string(),
                _ => uuid::Uuid::new_v4().to_string(),
            };
            let stored = StoredIdentity {
                version: IDENTITY_VERSION,
                daemon_id: daemon_id.clone(),
            };
            let bytes = serde_json::to_vec_pretty(&stored)?;
            write_atomic(&path, &bytes)
                .with_context(|| format!("writing daemon identity `{}`", path.display()))?;
            Ok(daemon_id)
        }
        Err(error) => {
            Err(error).with_context(|| format!("reading daemon identity `{}`", path.display()))
        }
    }
}

fn ensure_initializable(state_dir: &Path, identity_path: &Path) -> anyhow::Result<()> {
    let entries = std::fs::read_dir(state_dir)
        .with_context(|| format!("reading daemon state directory `{}`", state_dir.display()))?;
    for entry in entries {
        let entry = entry?;
        let path = entry.path();
        if path == identity_path || path.file_name().is_some_and(|name| name == LOCK_FILE) {
            continue;
        }
        bail!(
            "daemon identity `{}` is missing but state directory `{}` is not empty",
            identity_path.display(),
            state_dir.display()
        );
    }
    Ok(())
}

fn write_atomic(path: &Path, bytes: &[u8]) -> std::io::Result<()> {
    use std::io::Write;
    let temp = path.with_extension("json.tmp");
    let mut options = std::fs::OpenOptions::new();
    options.write(true).create(true).truncate(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    let mut file = options.open(&temp)?;
    file.write_all(bytes)?;
    file.sync_all()?;
    drop(file);
    std::fs::rename(&temp, path)
}

#[cfg(test)]
mod tests {
    use super::{IDENTITY_FILE, load_or_initialize};

    #[test]
    fn generated_identity_persists_and_matches() {
        let dir = tempfile::tempdir().unwrap();
        let first = load_or_initialize(None, dir.path()).unwrap();
        let second = load_or_initialize(Some(&first), dir.path()).unwrap();
        assert_eq!(first, second);
    }

    #[test]
    fn explicit_mismatch_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        let first = load_or_initialize(None, dir.path()).unwrap();
        let other = uuid::Uuid::new_v4().to_string();
        assert_ne!(first, other);
        assert!(load_or_initialize(Some(&other), dir.path()).is_err());
    }

    #[test]
    fn corrupt_identity_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(dir.path().join(IDENTITY_FILE), b"{not json").unwrap();
        assert!(load_or_initialize(None, dir.path()).is_err());
    }
}
