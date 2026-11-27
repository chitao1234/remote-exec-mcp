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

use std::collections::HashMap;
use std::path::{Path, PathBuf};

use crate::HostRuntimeState;
use crate::host_path::{self, ResolvedHostPath};
use crate::sandbox::{
    CompiledFilesystemSandbox, SandboxAccess, SandboxError, authorize_canonical_path,
    authorize_path, canonicalize_for_sandbox,
};

/// Caches directory authorization for multi-file operations such as patch.
#[derive(Default)]
pub struct PathAuthorizationCache {
    dirs: HashMap<PathBuf, PathBuf>,
}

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

    /// Build an authority for already-resolved absolute paths.
    pub fn for_sandbox(sandbox: Option<&'a CompiledFilesystemSandbox>) -> Self {
        Self {
            sandbox,
            default_workdir: Path::new(""),
            windows_posix_root: None,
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

    /// Resolve and authorize a path for a multi-file operation.
    ///
    /// Each parent directory is canonicalized and authorized once. Children
    /// reuse the cached canonical parent and are only rule-checked, except for
    /// symlink targets, which fall back to full resolution.
    pub fn resolve_cached_from(
        &self,
        cache: &mut PathAuthorizationCache,
        base: &Path,
        raw: &str,
        access: SandboxAccess,
    ) -> Result<ResolvedHostPath, SandboxError> {
        self.resolve_cached_from_known_leaf(cache, base, raw, access, None)
    }

    /// Cached resolution when the caller already knows whether the leaf is a
    /// symlink. Avoids a second `lstat` for multi-entry operations.
    pub fn resolve_cached_from_known_leaf(
        &self,
        cache: &mut PathAuthorizationCache,
        base: &Path,
        raw: &str,
        access: SandboxAccess,
        leaf_is_symlink: Option<bool>,
    ) -> Result<ResolvedHostPath, SandboxError> {
        let resolved =
            host_path::resolve_input_path_for_operation(base, raw, self.windows_posix_root);
        self.authorize_cached(cache, resolved.path(), access, leaf_is_symlink)?;
        Ok(resolved)
    }

    /// Authorize a native path discovered by traversal without converting its
    /// bytes into a different path. The caller uses this same path for I/O.
    pub(crate) fn authorize_cached(
        &self,
        cache: &mut PathAuthorizationCache,
        path: &Path,
        access: SandboxAccess,
        leaf_is_symlink: Option<bool>,
    ) -> Result<(), SandboxError> {
        let Some(sandbox) = self.sandbox else {
            return Ok(());
        };
        if !path.is_absolute() {
            return Err(SandboxError::NotAbsolute {
                path: path.to_path_buf(),
                access: Some(access),
            });
        }
        if sandbox.is_unrestricted(access) {
            return Ok(());
        }

        let (Some(parent), Some(leaf)) = (path.parent(), path.file_name()) else {
            authorize_path(Some(sandbox), access, path)?;
            return Ok(());
        };

        let canonical_parent = match cache.dirs.get(parent).cloned() {
            Some(canonical) => canonical,
            None => match canonicalize_and_authorize(sandbox, access, parent) {
                Ok(canonical) => {
                    cache.dirs.insert(parent.to_path_buf(), canonical.clone());
                    canonical
                }
                Err(_) => {
                    // A file-specific allow rule can authorize the leaf while
                    // its parent directory is not itself in the allow list.
                    authorize_path(Some(sandbox), access, path)?;
                    return Ok(());
                }
            },
        };

        let is_symlink = match leaf_is_symlink {
            Some(value) => value,
            None => match std::fs::symlink_metadata(path) {
                Ok(metadata) => metadata.file_type().is_symlink(),
                Err(err) if err.kind() == std::io::ErrorKind::NotFound => false,
                Err(_) => {
                    authorize_path(Some(sandbox), access, path)?;
                    return Ok(());
                }
            },
        };
        if is_symlink {
            authorize_path(Some(sandbox), access, path)?;
            return Ok(());
        }

        let canonical = canonical_parent.join(leaf);
        authorize_canonical_path(Some(sandbox), access, &canonical)?;
        Ok(())
    }

    /// Authorize replacing/unlinking an entry without following its leaf link.
    /// Parent resolution is cached; a file-specific allow does not need to
    /// authorize the parent directory itself.
    pub fn authorize_entry_cached(
        &self,
        cache: &mut PathAuthorizationCache,
        path: &Path,
        access: SandboxAccess,
    ) -> Result<(), SandboxError> {
        let Some(sandbox) = self.sandbox else {
            return Ok(());
        };
        if !path.is_absolute() {
            return Err(SandboxError::NotAbsolute {
                path: path.to_path_buf(),
                access: Some(access),
            });
        }
        if sandbox.is_unrestricted(access) {
            return Ok(());
        }
        let (Some(parent), Some(leaf)) = (path.parent(), path.file_name()) else {
            return authorize_path(Some(sandbox), access, path);
        };
        let parent = match cache.dirs.get(parent) {
            Some(parent) => parent.clone(),
            None => {
                let canonical = canonicalize_for_sandbox(parent)?;
                cache.dirs.insert(parent.to_path_buf(), canonical.clone());
                canonical
            }
        };
        authorize_canonical_path(Some(sandbox), access, &parent.join(leaf))
    }

    /// Resolve an exec/patch working directory.
    ///
    /// The `exec_cwd` sandbox applies to the exec starting cwd and is checked by
    /// the exec handler, not here. Patch and image operations authorize the
    /// resolved read/write paths instead.
    pub fn resolve_workdir(&self, raw: Option<&str>) -> Result<ResolvedHostPath, SandboxError> {
        match raw {
            None => Ok(ResolvedHostPath::new(self.default_workdir.to_path_buf())),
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

fn canonicalize_and_authorize(
    sandbox: &CompiledFilesystemSandbox,
    access: SandboxAccess,
    path: &Path,
) -> Result<PathBuf, SandboxError> {
    let canonical = canonicalize_for_sandbox(path)?;
    authorize_canonical_path(Some(sandbox), access, &canonical)?;
    Ok(canonical)
}

#[cfg(test)]
mod tests {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    use super::{PathAuthority, PathAuthorizationCache};
    use crate::HostRuntimeConfig;
    use crate::config::DEFAULT_MAX_OPEN_SESSIONS;
    use crate::sandbox::{SandboxAccess, SandboxError};
    use crate::state::build_runtime_state;
    use remote_exec_proto::sandbox::{FilesystemSandbox, SandboxPathList};

    #[cfg(unix)]
    #[test]
    fn native_cached_authorization_checks_the_actual_non_utf8_symlink() {
        use std::ffi::OsString;
        use std::os::unix::ffi::OsStringExt;
        use std::os::unix::fs::symlink;

        let temp = tempfile::tempdir().unwrap();
        let allowed = temp.path().join("allowed");
        std::fs::create_dir(&allowed).unwrap();
        let secret = temp.path().join("secret");
        std::fs::write(&secret, b"secret").unwrap();
        let link = allowed.join(OsString::from_vec(vec![0xff]));
        symlink(&secret, &link).unwrap();
        let sandbox = crate::sandbox::compile_filesystem_sandbox(&FilesystemSandbox {
            read: SandboxPathList {
                allow: Some(vec![allowed.to_str().unwrap().into()]),
                ..Default::default()
            },
            ..Default::default()
        })
        .unwrap();
        let authority = PathAuthority::for_sandbox(Some(&sandbox));
        let mut cache = PathAuthorizationCache::default();
        let error = authority
            .authorize_cached(&mut cache, &link, SandboxAccess::Read, Some(true))
            .unwrap_err();
        assert!(matches!(error, SandboxError::Denied { .. }));
        let expected = format!("\"{}/\\xFF\"", allowed.display());
        let diagnostic =
            SandboxError::denied("native path rejected").with_context(&link, SandboxAccess::Read);
        let path = diagnostic
            .facts()
            .into_iter()
            .find(|(key, _)| *key == "path")
            .unwrap()
            .1;
        assert_eq!(path.as_str(), Some(expected.as_str()));
        // An ordinary native filename stays usable inside the sandbox.
        std::fs::remove_file(&link).unwrap();
        std::fs::write(&link, b"allowed").unwrap();
        authority
            .authorize_cached(&mut cache, &link, SandboxAccess::Read, Some(false))
            .unwrap();
    }

    fn test_state(
        workdir: &std::path::Path,
        sandbox: Option<FilesystemSandbox>,
    ) -> crate::HostRuntimeState {
        build_runtime_state(HostRuntimeConfig {
            target: "path-authority-test".to_string(),
            daemon_id: "path-authority-test".to_string(),
            default_workdir: workdir.to_path_buf(),
            windows_posix_root: None,
            sandbox,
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
        let state = test_state(&workdir, None);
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

    #[tokio::test]
    async fn cached_resolution_checks_each_child_against_deny_rules() {
        let workdir = std::env::temp_dir().join(format!(
            "remote-exec-path-authority-cache-{}",
            uuid::Uuid::new_v4()
        ));
        let allowed = workdir.join("allowed");
        std::fs::create_dir_all(allowed.join(".git")).unwrap();
        std::fs::write(allowed.join("ok.txt"), b"ok").unwrap();
        std::fs::write(allowed.join(".git/config"), b"secret").unwrap();

        let sandbox = FilesystemSandbox {
            write: SandboxPathList {
                allow: Some(vec![allowed.display().to_string()]),
                deny: vec![allowed.join(".git").display().to_string()],
            },
            ..Default::default()
        };
        let state = test_state(&workdir, Some(sandbox));
        let authority = PathAuthority::for_state(&state);
        let mut cache = PathAuthorizationCache::default();

        authority
            .resolve_cached_from(&mut cache, &workdir, "allowed/ok.txt", SandboxAccess::Write)
            .unwrap();
        let denied = authority
            .resolve_cached_from(
                &mut cache,
                &workdir,
                "allowed/.git/config",
                SandboxAccess::Write,
            )
            .unwrap_err();
        assert!(matches!(denied, SandboxError::Denied { .. }));

        #[cfg(unix)]
        {
            let outside = workdir.join("outside");
            std::fs::create_dir_all(&outside).unwrap();
            std::fs::write(outside.join("file"), b"x").unwrap();
            std::os::unix::fs::symlink(&outside, allowed.join("escape")).unwrap();
            let escaped = authority
                .resolve_cached_from(
                    &mut cache,
                    &workdir,
                    "allowed/escape/file",
                    SandboxAccess::Write,
                )
                .unwrap_err();
            assert!(matches!(escaped, SandboxError::Denied { .. }));
        }

        let _ = std::fs::remove_dir_all(&workdir);
    }
}
