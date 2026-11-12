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
        tokio::fs::rename(from.path(), to.path()).await
    }

    pub async fn stat(&self, path: &ResolvedHostPath) -> std::io::Result<std::fs::Metadata> {
        tokio::fs::metadata(path.path()).await
    }
}
