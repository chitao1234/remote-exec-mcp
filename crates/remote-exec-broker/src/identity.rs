//! Stable broker identity persisted outside exec/transcript storage.

use std::path::{Path, PathBuf};

use anyhow::{Context, bail};
use serde::{Deserialize, Serialize};

const IDENTITY_FILE: &str = "identity.json";
const LOCK_FILE: &str = "identity.lock";
const IDENTITY_VERSION: u32 = 1;

#[derive(Debug, Clone)]
pub struct BrokerIdentity {
    pub broker_id: String,
    pub local_daemon_id: String,
}

#[derive(Debug, Serialize, Deserialize)]
struct StoredIdentity {
    version: u32,
    broker_id: String,
    local_daemon_id: String,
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
                    "broker state directory `{}` is locked by another process",
                    state_dir.display()
                );
            }
            Err(error) => Err(error)
                .with_context(|| format!("creating broker identity lock `{}`", path.display())),
        }
    }
}

impl Drop for IdentityLock {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.path);
    }
}

pub fn load_or_initialize(
    configured_broker_id: &str,
    state_dir: &Path,
) -> anyhow::Result<BrokerIdentity> {
    std::fs::create_dir_all(state_dir)
        .with_context(|| format!("creating broker state directory `{}`", state_dir.display()))?;
    let _lock = IdentityLock::acquire(state_dir)?;
    let path = state_dir.join(IDENTITY_FILE);

    match std::fs::read(&path) {
        Ok(bytes) => {
            let stored: StoredIdentity = serde_json::from_slice(&bytes)
                .with_context(|| format!("parsing broker identity `{}`", path.display()))?;
            if stored.version != IDENTITY_VERSION {
                bail!(
                    "unsupported broker identity version {} in `{}`",
                    stored.version,
                    path.display()
                );
            }
            if stored.broker_id.is_empty() || stored.local_daemon_id.is_empty() {
                bail!("broker identity `{}` has empty ids", path.display());
            }
            if !configured_broker_id.is_empty() && configured_broker_id != stored.broker_id {
                bail!(
                    "configured broker_id `{configured_broker_id}` does not match persisted broker identity `{}`",
                    stored.broker_id
                );
            }
            Ok(BrokerIdentity {
                broker_id: stored.broker_id,
                local_daemon_id: stored.local_daemon_id,
            })
        }
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
            ensure_initializable(state_dir, &path)?;
            let stored = StoredIdentity {
                version: IDENTITY_VERSION,
                broker_id: if configured_broker_id.is_empty() {
                    uuid::Uuid::new_v4().to_string()
                } else {
                    configured_broker_id.to_string()
                },
                local_daemon_id: uuid::Uuid::new_v4().to_string(),
            };
            let bytes = serde_json::to_vec_pretty(&stored)?;
            write_atomic(&path, &bytes)
                .with_context(|| format!("writing broker identity `{}`", path.display()))?;
            Ok(BrokerIdentity {
                broker_id: stored.broker_id,
                local_daemon_id: stored.local_daemon_id,
            })
        }
        Err(error) => {
            Err(error).with_context(|| format!("reading broker identity `{}`", path.display()))
        }
    }
}

fn ensure_initializable(state_dir: &Path, identity_path: &Path) -> anyhow::Result<()> {
    let mut entries = std::fs::read_dir(state_dir)
        .with_context(|| format!("reading broker state directory `{}`", state_dir.display()))?;
    for entry in entries.by_ref() {
        let entry = entry?;
        let path = entry.path();
        if path == identity_path || path.file_name().is_some_and(|name| name == LOCK_FILE) {
            continue;
        }
        bail!(
            "broker identity `{}` is missing but state directory `{}` is not empty",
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
    fn generated_identity_persists_and_matches_on_reload() {
        let dir = tempfile::tempdir().unwrap();
        let first = load_or_initialize("", dir.path()).unwrap();
        assert!(!first.broker_id.is_empty());
        assert!(!first.local_daemon_id.is_empty());
        let second = load_or_initialize(&first.broker_id, dir.path()).unwrap();
        assert_eq!(first.broker_id, second.broker_id);
        assert_eq!(first.local_daemon_id, second.local_daemon_id);
    }

    #[test]
    fn explicit_identity_mismatch_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        let id = uuid::Uuid::new_v4().to_string();
        load_or_initialize(&id, dir.path()).unwrap();
        let other = uuid::Uuid::new_v4().to_string();
        assert!(load_or_initialize(&other, dir.path()).is_err());
    }

    #[test]
    fn corrupt_identity_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(dir.path().join(IDENTITY_FILE), b"{not json").unwrap();
        assert!(load_or_initialize("", dir.path()).is_err());
    }

    #[test]
    fn missing_identity_in_nonempty_state_dir_fails_closed() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(dir.path().join("other-state.json"), b"{}").unwrap();
        assert!(load_or_initialize("", dir.path()).is_err());
    }
}
