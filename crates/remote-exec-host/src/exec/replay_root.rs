//! Per-daemon ownership of replay storage.
//!
//! The file backend uses short, exclusive capture paths beneath the configured
//! root. Memory storage does not access that root.

use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};

use crate::config::{ExecReplayConfig, ExecReplayStorage};
use crate::error::io_context;

use super::replay_log::ReplayLog;

#[derive(Clone)]
pub(crate) struct ReplayRoot {
    inner: Arc<Inner>,
}

struct Inner {
    config: ExecReplayConfig,
    daemon_id: String,
    run: Mutex<Option<Run>>,
}

struct Run {
    path: PathBuf,
    next_file: u64,
}

impl ReplayRoot {
    pub(crate) fn new(config: ExecReplayConfig, daemon_id: String) -> Self {
        Self {
            inner: Arc::new(Inner {
                daemon_id,
                config,
                run: Mutex::new(None),
            }),
        }
    }

    pub(crate) fn open(&self) -> std::io::Result<ReplayLog> {
        if self.inner.config.storage == ExecReplayStorage::Memory {
            return ReplayLog::create_memory(self.inner.config.window_bytes);
        }
        let mut run = self.inner.run.lock().unwrap_or_else(|p| p.into_inner());
        if run.is_none() {
            *run = Some(self.prepare()?);
        }
        let run = run.as_mut().expect("prepared replay run");
        while run.next_file <= u64::from(u32::MAX) {
            let path = run.path.join(format!("{:08x}.bin", run.next_file));
            run.next_file += 1;
            match ReplayLog::create_blocking(&path, self.inner.config.window_bytes) {
                Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => continue,
                result => return result,
            }
        }
        Err(std::io::Error::other("replay file namespace is exhausted"))
    }

    fn cleanup_legacy(&self) {
        // Only canonical UUIDs have an unambiguous old directory spelling.
        // Do not reproduce the legacy sanitizer's aliases for arbitrary names.
        if !uuid::Uuid::parse_str(&self.inner.daemon_id)
            .is_ok_and(|id| id.to_string() == self.inner.daemon_id)
        {
            return;
        }
        let mut roots = vec![self.inner.config.dir.clone()];
        let default = ExecReplayConfig::default().dir;
        if self.inner.config.dir == default {
            if let Some(parent) = default.parent() {
                roots.push(parent.join("exec-replay"));
            }
        }
        for root in roots {
            let old = root.join(&self.inner.daemon_id);
            match std::fs::symlink_metadata(&old) {
                Ok(metadata) if metadata.is_dir() && !metadata.file_type().is_symlink() => {
                    remove_old_run(&old);
                }
                Ok(_) => {}
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
                Err(error) => {
                    tracing::warn!(path = %old.display(), %error, "checking old exec replay directory failed")
                }
            }
        }
    }

    fn prepare(&self) -> std::io::Result<Run> {
        let daemon_dir = daemon_directory(&self.inner.config.dir, &self.inner.daemon_id);
        std::fs::create_dir_all(&daemon_dir).map_err(|error| {
            io_context(
                error,
                format!("creating exec replay directory `{}`", daemon_dir.display()),
            )
        })?;
        restrict_to_owner(&daemon_dir);
        // The process-lifetime daemon owner serializes restarts. Directory
        // creation still claims this run exclusively instead of truncating a
        // previous run merely because a short candidate name happened to match.
        let start = uuid::Uuid::new_v4().as_u128() as u32;
        let mut slot = start;
        let path = loop {
            let path = daemon_dir.join(format!("{slot:08x}"));
            match std::fs::create_dir(&path) {
                Ok(()) => break path,
                Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => {
                    slot = slot.wrapping_add(1);
                    if slot == start {
                        return Err(std::io::Error::other("replay run namespace is exhausted"));
                    }
                }
                Err(error) => {
                    return Err(io_context(
                        error,
                        format!(
                            "preparing exec replay directory `{}`",
                            self.inner.config.dir.display()
                        ),
                    ));
                }
            }
        };
        restrict_to_owner(&path);
        self.cleanup_legacy();
        match std::fs::read_dir(&daemon_dir) {
            Ok(items) => {
                for item in items {
                    let item = match item {
                        Ok(item) => item,
                        Err(error) => {
                            tracing::warn!(path = %daemon_dir.display(), %error, "reading stale exec replay entry failed");
                            continue;
                        }
                    };
                    if item.file_name().to_string_lossy().eq_ignore_ascii_case(
                        path.file_name()
                            .and_then(|name| name.to_str())
                            .expect("hexadecimal run name"),
                    ) {
                        continue;
                    }
                    match item.file_type() {
                        Ok(kind) if kind.is_dir() => remove_old_run(&item.path()),
                        Ok(_) => {}
                        Err(error) => {
                            tracing::warn!(path = %item.path().display(), %error, "checking stale exec replay entry failed")
                        }
                    }
                }
            }
            Err(error) => {
                tracing::warn!(path = %daemon_dir.display(), %error, "listing stale exec replay directories failed")
            }
        }
        Ok(Run { path, next_file: 0 })
    }
}

fn remove_old_run(path: &Path) {
    if let Err(error) = std::fs::remove_dir_all(path) {
        if error.kind() != std::io::ErrorKind::NotFound {
            tracing::warn!(path = %path.display(), %error, "removing old exec replay directory failed");
        }
    }
}

/// UUIDs retain all 128 identity bits. The raw-string branch is injective too:
/// its terminal directory keeps one identity from being another's ancestor.
fn daemon_directory(root: &Path, daemon_id: &str) -> PathBuf {
    let canonical = uuid::Uuid::parse_str(daemon_id)
        .ok()
        .filter(|id| id.to_string() == daemon_id);
    let mut path;
    let encoded;
    if let Some(id) = canonical {
        path = root.join("u");
        encoded = id.simple().to_string();
    } else {
        use std::fmt::Write;
        path = root.join("x");
        let mut raw = String::with_capacity(daemon_id.len() * 2);
        for byte in daemon_id.as_bytes() {
            write!(&mut raw, "{byte:02x}").expect("String write");
        }
        encoded = raw;
    }
    for chunk in encoded.as_bytes().chunks(8) {
        path.push(std::str::from_utf8(chunk).expect("hexadecimal component"));
    }
    if canonical.is_none() {
        path.push("r");
    }
    path
}

#[cfg(unix)]
pub(super) fn restrict_to_owner(path: &Path) {
    use std::os::unix::fs::PermissionsExt;
    let _ = std::fs::set_permissions(path, std::fs::Permissions::from_mode(0o700));
}

#[cfg(not(unix))]
pub(super) fn restrict_to_owner(_path: &Path) {}

#[cfg(test)]
mod tests {
    use super::{ReplayRoot, daemon_directory};
    use crate::config::{ExecReplayConfig, ExecReplayStorage};

    fn config(root: &std::path::Path) -> ExecReplayConfig {
        ExecReplayConfig {
            dir: root.to_path_buf(),
            window_bytes: 1024,
            total_bytes: 4096,
            ..ExecReplayConfig::default()
        }
    }

    #[test]
    fn generated_paths_fit_8_3_and_preserve_identity() {
        let root = tempfile::tempdir().unwrap();
        for id in [
            "9d2fd858-1907-477d-a284-91847613dd84",
            "../escape",
            ".._escape",
            "abcd",
            "abcde",
            "",
            "é",
        ] {
            let replay = ReplayRoot::new(config(root.path()), id.to_string());
            let log = replay.open().unwrap();
            for component in log
                .path()
                .unwrap()
                .strip_prefix(root.path())
                .unwrap()
                .components()
            {
                let name = component.as_os_str().to_str().unwrap();
                let mut parts = name.split('.');
                let stem = parts.next().unwrap();
                assert!(!stem.is_empty() && stem.len() <= 8, "{name}");
                assert!(stem.bytes().all(|byte| byte.is_ascii_alphanumeric()));
                if let Some(extension) = parts.next() {
                    assert!(!extension.is_empty() && extension.len() <= 3, "{name}");
                }
                assert!(parts.next().is_none(), "{name}");
            }
        }
        assert_ne!(
            daemon_directory(root.path(), "../escape"),
            daemon_directory(root.path(), ".._escape"),
        );
        let short = daemon_directory(root.path(), "abcd");
        let long = daemon_directory(root.path(), "abcde");
        assert!(!long.starts_with(short));
    }

    #[test]
    fn memory_replay_does_not_create_or_touch_the_configured_directory() {
        let root = tempfile::tempdir().unwrap();
        let replay_root = ReplayRoot::new(
            ExecReplayConfig {
                storage: ExecReplayStorage::Memory,
                dir: root.path().join("must-not-exist"),
                window_bytes: 1024,
                total_bytes: 4096,
            },
            "daemon-memory".into(),
        );
        let log = replay_root.open().unwrap();
        assert!(log.path().is_none());
        assert!(!root.path().join("must-not-exist").exists());
    }

    #[test]
    fn replay_file_collisions_preserve_existing_data_through_namespace_exhaustion() {
        let root = tempfile::tempdir().unwrap();
        let replay = ReplayRoot::new(config(root.path()), "daemon-a".into());
        let first = replay.open().unwrap();
        let run = first.path().unwrap().parent().unwrap();
        let occupied = run.join("00000001.bin");
        std::fs::write(&occupied, b"reserved").unwrap();
        let next = replay.open().unwrap();
        assert_eq!(next.path().unwrap(), run.join("00000002.bin"));
        assert_eq!(std::fs::read(&occupied).unwrap(), b"reserved");

        // Jump to the final slot so exhaustion can be checked without filling
        // the replay directory with every possible name.
        replay.inner.run.lock().unwrap().as_mut().unwrap().next_file = u64::from(u32::MAX);
        let last = run.join("ffffffff.bin");
        std::fs::write(&last, b"last capture").unwrap();
        for _ in 0..2 {
            let Err(error) = replay.open() else {
                panic!("an exhausted replay namespace accepted another capture");
            };
            assert_eq!(error.kind(), std::io::ErrorKind::Other);
            assert_eq!(error.to_string(), "replay file namespace is exhausted");
            assert_eq!(std::fs::read(&last).unwrap(), b"last capture");
        }
    }

    #[test]
    fn replay_root_creation_can_retry_after_a_file_blocks_its_directory() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path().join("replay");
        std::fs::write(&root, b"keep this file").unwrap();
        let replay = ReplayRoot::new(config(&root), "daemon-a".into());
        let Err(error) = replay.open() else {
            panic!("replay root is a regular file");
        };
        assert!(error.to_string().contains("creating exec replay directory"));
        assert_eq!(std::fs::read(&root).unwrap(), b"keep this file");

        std::fs::rename(&root, temp.path().join("kept")).unwrap();
        let capture = replay.open().unwrap();
        assert!(capture.path().unwrap().starts_with(&root));
        assert!(capture.path().unwrap().is_file());
        assert_eq!(
            std::fs::read(temp.path().join("kept")).unwrap(),
            b"keep this file"
        );
    }

    #[test]
    fn legacy_cleanup_is_limited_to_the_exact_uuid_owner() {
        let root = tempfile::tempdir().unwrap();
        let id = "9d2fd858-1907-477d-a284-91847613dd84";
        let old = root.path().join(id).join("inst_old/sess_old");
        let other = root.path().join("00000000-0000-4000-8000-000000000001");
        std::fs::create_dir_all(&old).unwrap();
        std::fs::write(old.join("output.log"), b"stale").unwrap();
        std::fs::create_dir_all(&other).unwrap();
        ReplayRoot::new(config(root.path()), id.into())
            .open()
            .unwrap();
        assert!(!root.path().join(id).exists());
        assert!(other.exists());
        let ambiguous = root.path().join(".._escape");
        std::fs::create_dir_all(&ambiguous).unwrap();
        ReplayRoot::new(config(root.path()), "../escape".into())
            .open()
            .unwrap();
        assert!(ambiguous.exists());
    }

    #[cfg(unix)]
    #[test]
    fn unreadable_stale_run_does_not_block_a_new_run() {
        use std::os::unix::fs::PermissionsExt;

        let root = tempfile::tempdir().unwrap();
        let first = ReplayRoot::new(config(root.path()), "daemon-a".into());
        let capture = first.open().unwrap();
        let old = capture.path().unwrap().parent().unwrap().to_path_buf();
        drop(capture);
        drop(first);
        let orphan = old.join("orphan");
        std::fs::write(&orphan, b"left by interrupted process").unwrap();
        std::fs::set_permissions(&old, std::fs::Permissions::from_mode(0o000)).unwrap();

        let new = ReplayRoot::new(config(root.path()), "daemon-a".into()).open();
        if old.exists() {
            std::fs::set_permissions(&old, std::fs::Permissions::from_mode(0o700)).unwrap();
            assert!(orphan.exists());
        }
        assert!(new.unwrap().path().unwrap().exists());
    }

    #[tokio::test]
    async fn cleanup_releases_one_file_and_restart_only_cleans_its_daemon() {
        let root = tempfile::tempdir().unwrap();
        let first = ReplayRoot::new(config(root.path()), "daemon-a".into());
        let other = ReplayRoot::new(config(root.path()), "daemon-b".into());
        let mut one = first.open().unwrap();
        let mut two = first.open().unwrap();
        let mut separate = other.open().unwrap();
        two.append("kept").await.unwrap();
        separate.append("other daemon").await.unwrap();
        let one_path = one.path().unwrap().to_path_buf();
        one.remove_file().await.unwrap();
        assert!(!one_path.exists());
        assert_eq!(two.read(0, 100).await.unwrap().text, "kept");
        let old = two.path().unwrap().to_path_buf();
        drop(two);
        drop(first);
        std::fs::write(&old, b"left by interrupted process").unwrap();
        let restarted = ReplayRoot::new(config(root.path()), "daemon-a".into());
        let new = restarted.open().unwrap();
        assert!(!old.exists());
        assert!(new.path().unwrap().exists());
        assert_eq!(separate.read(0, 100).await.unwrap().text, "other daemon");
    }
}
