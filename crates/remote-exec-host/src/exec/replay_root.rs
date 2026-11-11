//! Per-daemon root for session replay logs.
//!
//! Layout: `<dir>/<daemon>/<instance>/<session>/output.log`. The first exec
//! session of a process initializes the root and removes instance directories
//! left by earlier daemon runs, so stale sessions never accumulate.

use std::sync::{Arc, Mutex};

use crate::config::ExecReplayConfig;

use super::replay_log::{ReplayLog, cleanup_other_instances_blocking};

#[derive(Clone)]
pub(crate) struct ReplayRoot {
    inner: Arc<Inner>,
}

struct Inner {
    config: ExecReplayConfig,
    daemon_dir: String,
    instance_id: String,
    prepared: Mutex<bool>,
}

impl ReplayRoot {
    pub(crate) fn new(config: ExecReplayConfig, daemon_id: String, instance_id: String) -> Self {
        Self {
            inner: Arc::new(Inner {
                config,
                daemon_dir: sanitize_component(&daemon_id),
                instance_id,
                prepared: Mutex::new(false),
            }),
        }
    }

    pub(crate) fn open(&self, session_id: &str) -> std::io::Result<ReplayLog> {
        self.prepare()?;
        ReplayLog::open_blocking(
            &self.inner.config.dir,
            &self.inner.daemon_dir,
            &self.inner.instance_id,
            session_id,
            self.inner.config.window_bytes,
        )
    }

    fn prepare(&self) -> std::io::Result<()> {
        let mut prepared = self
            .inner
            .prepared
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        if *prepared {
            return Ok(());
        }
        let daemon_dir = self.inner.config.dir.join(&self.inner.daemon_dir);
        std::fs::create_dir_all(&daemon_dir)?;
        restrict_to_owner(&daemon_dir);
        cleanup_other_instances_blocking(
            &self.inner.config.dir,
            &self.inner.daemon_dir,
            &self.inner.instance_id,
        )?;
        *prepared = true;
        Ok(())
    }
}

#[cfg(unix)]
pub(super) fn restrict_to_owner(path: &std::path::Path) {
    use std::os::unix::fs::PermissionsExt;

    let _ = std::fs::set_permissions(path, std::fs::Permissions::from_mode(0o700));
}

#[cfg(not(unix))]
pub(super) fn restrict_to_owner(_path: &std::path::Path) {}

fn sanitize_component(value: &str) -> String {
    let sanitized: String = value
        .chars()
        .map(|ch| {
            if ch.is_ascii_alphanumeric() || matches!(ch, '-' | '_' | '.') {
                ch
            } else {
                '_'
            }
        })
        .collect();
    if sanitized.is_empty() || sanitized == "." || sanitized == ".." {
        "daemon".to_string()
    } else {
        sanitized
    }
}

#[cfg(test)]
mod tests {
    use crate::config::ExecReplayConfig;

    use super::{ReplayRoot, sanitize_component};

    fn config(root: &std::path::Path) -> ExecReplayConfig {
        ExecReplayConfig {
            dir: root.to_path_buf(),
            window_bytes: 1024,
            total_bytes: 4096,
        }
    }

    #[test]
    fn daemon_names_are_sanitized_for_the_filesystem() {
        assert_eq!(sanitize_component("builder-a"), "builder-a");
        assert_eq!(sanitize_component("../escape"), ".._escape");
        assert_eq!(sanitize_component(""), "daemon");
        assert_eq!(sanitize_component(".."), "daemon");
    }

    #[test]
    fn open_removes_stale_instance_directories() {
        let root = tempfile::tempdir().unwrap();
        let stale = root.path().join("daemon/inst_stale/sess_one");
        std::fs::create_dir_all(&stale).unwrap();
        let replay = ReplayRoot::new(
            config(root.path()),
            "daemon".to_string(),
            "inst_current".to_string(),
        );
        replay.open("sess_new").unwrap();
        assert!(!root.path().join("daemon/inst_stale").exists());
        assert!(
            root.path()
                .join("daemon/inst_current/sess_new/output.log")
                .exists()
        );
    }
}
