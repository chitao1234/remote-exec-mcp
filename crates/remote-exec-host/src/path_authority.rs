//! One place for path resolution, sandbox authorization, and file access.
//!
//! The implementation is portable on purpose: it works on targets without
//! `openat2` or `openat` (Windows, POSIX systems without those syscalls, and
//! the C++ daemon). It resolves host path semantics, authorizes the requested
//! access, and then
//! performs the operation on the resolved path. A Linux `openat2`
//! implementation can replace the internals when available without changing
//! this interface. The portable path leaves a small TOCTOU window between
//! authorization and the filesystem operation.

use std::path::Path;

use crate::HostRuntimeState;
use crate::host_path::{self, ResolvedHostPath};
use crate::sandbox::{CompiledFilesystemSandbox, SandboxAccess, SandboxError, authorize_path};

/// Resolves operation paths and enforces the endpoint sandbox.
pub struct PathAuthority<'a> {
    sandbox: Option<&'a CompiledFilesystemSandbox>,
    default_workdir: &'a Path,
    windows_posix_root: Option<&'a Path>,
}

impl<'a> PathAuthority<'a> {
    pub fn for_state(state: &'a HostRuntimeState) -> Self {
        Self {
            sandbox: state.sandbox.as_ref(),
            default_workdir: state.config.default_workdir.as_path(),
            windows_posix_root: state.config.windows_posix_root.as_deref(),
        }
    }

    /// Resolve against the default workdir and authorize the requested access.
    pub fn resolve(
        &self,
        raw: &str,
        access: SandboxAccess,
    ) -> Result<ResolvedHostPath, SandboxError> {
        self.resolve_from(self.default_workdir, raw, access)
    }

    /// Resolve against an explicit base and authorize the requested access.
    pub fn resolve_from(
        &self,
        base: &Path,
        raw: &str,
        access: SandboxAccess,
    ) -> Result<ResolvedHostPath, SandboxError> {
        let resolved =
            host_path::resolve_input_path_for_operation(base, raw, self.windows_posix_root);
        authorize_path(self.sandbox, access, resolved.path())?;
        Ok(resolved)
    }

    /// Resolve an exec/patch working directory.
    ///
    /// The `exec_cwd` sandbox applies to the exec starting cwd and is checked by
    /// the exec handler, not here. Patch and image operations authorize the
    /// resolved read/write paths instead.
    pub fn resolve_workdir(&self, raw: Option<&str>) -> Result<ResolvedHostPath, SandboxError> {
        match raw {
            None => Ok(ResolvedHostPath::new(
                self.default_workdir.display().to_string(),
                self.default_workdir.to_path_buf(),
            )),
            Some(raw) => Ok(host_path::resolve_input_path_for_operation(
                self.default_workdir,
                raw,
                self.windows_posix_root,
            )),
        }
    }

    /// Authorize an already resolved path.
    pub fn authorize(
        &self,
        access: SandboxAccess,
        path: &ResolvedHostPath,
    ) -> Result<(), SandboxError> {
        authorize_path(self.sandbox, access, path.path())
    }

    pub async fn open_read(&self, path: &ResolvedHostPath) -> std::io::Result<tokio::fs::File> {
        tokio::fs::File::open(path.path()).await
    }

    pub async fn open_write(
        &self,
        path: &ResolvedHostPath,
        create_parent: bool,
    ) -> std::io::Result<tokio::fs::File> {
        if create_parent {
            if let Some(parent) = path.path().parent() {
                tokio::fs::create_dir_all(parent).await?;
            }
        }
        tokio::fs::OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .open(path.path())
            .await
    }

    pub async fn rename(
        &self,
        from: &ResolvedHostPath,
        to: &ResolvedHostPath,
    ) -> std::io::Result<()> {
        if let Some(parent) = to.path().parent() {
            tokio::fs::create_dir_all(parent).await?;
        }
        tokio::fs::rename(from.path(), to.path()).await
    }

    pub async fn remove(&self, path: &ResolvedHostPath) -> std::io::Result<()> {
        tokio::fs::remove_file(path.path()).await
    }

    pub async fn stat(&self, path: &ResolvedHostPath) -> std::io::Result<std::fs::Metadata> {
        tokio::fs::metadata(path.path()).await
    }
}

#[cfg(test)]
mod tests {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    use super::PathAuthority;
    use crate::HostRuntimeConfig;
    use crate::config::DEFAULT_MAX_OPEN_SESSIONS;
    use crate::sandbox::SandboxAccess;
    use crate::state::build_runtime_state;

    fn test_state(workdir: &std::path::Path) -> crate::HostRuntimeState {
        build_runtime_state(HostRuntimeConfig {
            target: "path-authority-test".to_string(),
            daemon_id: "path-authority-test".to_string(),
            default_workdir: workdir.to_path_buf(),
            windows_posix_root: None,
            sandbox: None,
            enable_transfer_compression: false,
            transfer_limits: remote_exec_proto::transfer::TransferLimits::default(),
            max_open_sessions: DEFAULT_MAX_OPEN_SESSIONS,
            allow_login_shell: false,
            allow_exec: false,
            allow_apply_patch: false,
            pty: crate::PtyMode::None,
            default_shell: None,
            yield_time: crate::YieldTimeConfig::default(),
            exec_replay: crate::ExecReplayConfig {
                dir: workdir.join("exec-replay"),
                ..Default::default()
            },
            port_forward_limits: Default::default(),
            experimental_apply_patch_target_encoding_autodetect: false,
            process_environment: crate::ProcessEnvironment::capture_current(),
        })
        .unwrap()
    }

    #[tokio::test]
    async fn open_write_read_stat_rename_and_remove_round_trip() {
        let workdir = std::env::temp_dir().join(format!(
            "remote-exec-path-authority-{}",
            uuid::Uuid::new_v4()
        ));
        std::fs::create_dir_all(&workdir).unwrap();
        let state = test_state(&workdir);
        let authority = PathAuthority::for_state(&state);

        let source = authority
            .resolve("nested/one.txt", SandboxAccess::Write)
            .unwrap();
        let mut file = authority.open_write(&source, true).await.unwrap();
        file.write_all(b"hello").await.unwrap();
        file.flush().await.unwrap();
        drop(file);

        assert_eq!(authority.stat(&source).await.unwrap().len(), 5);
        let mut file = authority.open_read(&source).await.unwrap();
        let mut text = String::new();
        file.read_to_string(&mut text).await.unwrap();
        assert_eq!(text, "hello");
        assert!(authority.stat(&source).await.unwrap().is_file());

        let destination = authority
            .resolve("nested/two.txt", SandboxAccess::Write)
            .unwrap();
        authority.rename(&source, &destination).await.unwrap();
        assert!(authority.open_read(&source).await.is_err());
        assert_eq!(authority.stat(&destination).await.unwrap().len(), 5);
        authority.remove(&destination).await.unwrap();
        assert!(authority.stat(&destination).await.is_err());

        let _ = std::fs::remove_dir_all(&workdir);
    }
}
