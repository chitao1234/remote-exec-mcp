use std::ffi::OsString;
use std::path::{Path, PathBuf};

use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::sandbox::{FilesystemSandbox, SandboxPathList};

use crate::{host_path, path_compare};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SandboxAccess {
    ExecCwd,
    Read,
    Write,
}

impl SandboxAccess {
    pub fn label(self) -> &'static str {
        match self {
            Self::ExecCwd => "exec_cwd",
            Self::Read => "read",
            Self::Write => "write",
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SandboxError {
    Denied {
        message: String,
        path: Option<PathBuf>,
        access: Option<SandboxAccess>,
        rule: Option<PathBuf>,
    },
    NotAbsolute {
        path: PathBuf,
        access: Option<SandboxAccess>,
    },
}

impl SandboxError {
    pub(crate) fn denied(message: impl Into<String>) -> Self {
        Self::Denied {
            message: message.into(),
            path: None,
            access: None,
            rule: None,
        }
    }

    fn denied_path(
        message: impl Into<String>,
        path: &Path,
        access: SandboxAccess,
        rule: Option<&Path>,
    ) -> Self {
        Self::Denied {
            message: message.into(),
            path: Some(path.to_path_buf()),
            access: Some(access),
            rule: rule.map(Path::to_path_buf),
        }
    }

    pub(crate) fn with_context(mut self, path: &Path, access: SandboxAccess) -> Self {
        match &mut self {
            Self::Denied {
                path: denied_path,
                access: denied_access,
                ..
            } => {
                if denied_path.is_none() {
                    *denied_path = Some(path.to_path_buf());
                }
                if denied_access.is_none() {
                    *denied_access = Some(access);
                }
            }
            Self::NotAbsolute {
                path: not_absolute_path,
                access: denied_access,
            } => {
                *not_absolute_path = path.to_path_buf();
                *denied_access = Some(access);
            }
        }
        self
    }

    pub(crate) fn facts(&self) -> Vec<(&'static str, ExtensionValue)> {
        let mut facts = Vec::new();
        match self {
            Self::Denied {
                path, access, rule, ..
            } => {
                if let Some(path) = path {
                    facts.push((
                        "path",
                        ExtensionValue::string(host_path::display_path(path)),
                    ));
                }
                if let Some(access) = access {
                    facts.push(("access", ExtensionValue::string(access.label())));
                }
                if let Some(rule) = rule {
                    facts.push((
                        "sandbox_rule",
                        ExtensionValue::string(host_path::display_path(rule)),
                    ));
                }
            }
            Self::NotAbsolute { path, access } => {
                facts.push(("reason", ExtensionValue::string("path_not_absolute")));
                facts.push((
                    "path",
                    ExtensionValue::string(host_path::display_path(path)),
                ));
                if let Some(access) = access {
                    facts.push(("access", ExtensionValue::string(access.label())));
                }
            }
        }
        facts
    }
}

impl std::fmt::Display for SandboxError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Denied { message, .. } => f.write_str(message),
            Self::NotAbsolute { path, .. } => {
                write!(f, "path `{}` is not absolute", path.display())
            }
        }
    }
}

impl std::error::Error for SandboxError {}

#[derive(Debug, Clone, Default)]
pub struct CompiledFilesystemSandbox {
    exec_cwd: CompiledSandboxPathList,
    read: CompiledSandboxPathList,
    write: CompiledSandboxPathList,
}

impl CompiledFilesystemSandbox {
    fn list(&self, access: SandboxAccess) -> &CompiledSandboxPathList {
        match access {
            SandboxAccess::ExecCwd => &self.exec_cwd,
            SandboxAccess::Read => &self.read,
            SandboxAccess::Write => &self.write,
        }
    }

    pub(crate) fn is_unrestricted(&self, access: SandboxAccess) -> bool {
        let rules = self.list(access);
        rules.allow.is_none() && rules.deny.is_empty()
    }
}

#[derive(Debug, Clone, Default)]
struct CompiledSandboxPathList {
    allow: Option<Vec<PathBuf>>,
    deny: Vec<PathBuf>,
}

pub fn compile_filesystem_sandbox(
    sandbox: &FilesystemSandbox,
) -> Result<CompiledFilesystemSandbox, SandboxError> {
    Ok(CompiledFilesystemSandbox {
        exec_cwd: compile_list("exec_cwd", &sandbox.exec_cwd)?,
        read: compile_list("read", &sandbox.read)?,
        write: compile_list("write", &sandbox.write)?,
    })
}

pub fn authorize_path(
    sandbox: Option<&CompiledFilesystemSandbox>,
    access: SandboxAccess,
    path: &Path,
) -> Result<(), SandboxError> {
    if !path.is_absolute() {
        return Err(SandboxError::NotAbsolute {
            path: path.to_path_buf(),
            access: Some(access),
        });
    }

    let Some(sandbox) = sandbox else {
        return Ok(());
    };

    if sandbox.is_unrestricted(access) {
        return Ok(());
    }

    let resolved =
        canonicalize_for_sandbox(path).map_err(|error| error.with_context(path, access))?;
    authorize_canonical_path(Some(sandbox), access, &resolved)
}

pub(crate) fn authorize_canonical_path(
    sandbox: Option<&CompiledFilesystemSandbox>,
    access: SandboxAccess,
    resolved: &Path,
) -> Result<(), SandboxError> {
    let Some(sandbox) = sandbox else {
        return Ok(());
    };

    let rules = sandbox.list(access);
    if rules.allow.is_none() && rules.deny.is_empty() {
        return Ok(());
    }

    if let Some(deny_root) = rules
        .deny
        .iter()
        .find(|deny_root| path_compare::path_is_within(resolved, deny_root))
    {
        return Err(SandboxError::denied_path(
            format!(
                "{} access to `{}` is denied by sandbox rule `{}`",
                access.label(),
                resolved.display(),
                deny_root.display()
            ),
            resolved,
            access,
            Some(deny_root),
        ));
    }

    if let Some(allow) = &rules.allow {
        if !allow
            .iter()
            .any(|allow_root| path_compare::path_is_within(resolved, allow_root))
        {
            return Err(SandboxError::denied_path(
                format!(
                    "{} access to `{}` is outside the configured sandbox",
                    access.label(),
                    resolved.display()
                ),
                resolved,
                access,
                None,
            ));
        }
    }

    Ok(())
}

fn compile_list(
    label: &str,
    list: &SandboxPathList,
) -> Result<CompiledSandboxPathList, SandboxError> {
    Ok(CompiledSandboxPathList {
        allow: list
            .allow
            .as_ref()
            .map(|allow| {
                allow
                    .iter()
                    .map(|entry| compile_root(label, "allow", entry))
                    .collect::<Result<Vec<_>, _>>()
            })
            .transpose()?,
        deny: list
            .deny
            .iter()
            .map(|entry| compile_root(label, "deny", entry))
            .collect::<Result<Vec<_>, _>>()?,
    })
}

fn compile_root(access_label: &str, list_label: &str, raw: &str) -> Result<PathBuf, SandboxError> {
    let normalized = host_path::resolve_absolute_input_path(raw, None).ok_or_else(|| {
        SandboxError::denied(format!(
            "sandbox {access_label}.{list_label} path `{raw}` is not absolute"
        ))
    })?;
    canonicalize_for_sandbox(&normalized).map_err(|err| {
        SandboxError::denied(format!(
            "sandbox {access_label}.{list_label} path `{}` is invalid: {err}",
            normalized.display()
        ))
    })
}

pub(crate) fn canonicalize_for_sandbox(path: &Path) -> Result<PathBuf, SandboxError> {
    let normalized = host_path::lexical_normalize(path);
    match std::fs::canonicalize(&normalized) {
        Ok(canonical) => return Ok(host_path::lexical_normalize(&canonical)),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
        Err(error) => {
            return Err(SandboxError::denied(format!(
                "unable to canonicalize `{}`: {error}",
                normalized.display()
            )));
        }
    }

    // A missing suffix or dangling link still needs component-wise handling
    // to recover the canonical existing ancestor. Existing paths took the
    // direct canonicalize path above.
    let mut probe = normalized.as_path();
    let mut missing_components = Vec::<OsString>::new();

    let canonical = loop {
        match std::fs::symlink_metadata(probe) {
            Ok(_) => match std::fs::canonicalize(probe) {
                Ok(canonical) => break canonical,
                Err(err) if err.kind() == std::io::ErrorKind::NotFound => {}
                Err(err) => {
                    return Err(SandboxError::denied(format!(
                        "unable to canonicalize `{}`: {err}",
                        normalized.display()
                    )));
                }
            },
            Err(err) if err.kind() == std::io::ErrorKind::NotFound => {}
            Err(err) => {
                return Err(SandboxError::denied(format!(
                    "unable to canonicalize `{}`: {err}",
                    normalized.display()
                )));
            }
        }

        let component = probe.file_name().ok_or_else(|| {
            SandboxError::denied(format!(
                "unable to resolve an existing ancestor for `{}`",
                normalized.display()
            ))
        })?;
        missing_components.push(component.to_os_string());
        probe = probe
            .parent()
            .filter(|parent| *parent != probe)
            .ok_or_else(|| {
                SandboxError::denied(format!(
                    "unable to resolve an existing ancestor for `{}`",
                    normalized.display()
                ))
            })?;
    };

    let mut rebuilt = host_path::lexical_normalize(&canonical);
    for component in missing_components.iter().rev() {
        rebuilt.push(component);
    }
    Ok(host_path::lexical_normalize(&rebuilt))
}

#[cfg(test)]
mod tests {
    use std::path::Path;

    use remote_exec_proto::sandbox::{FilesystemSandbox, SandboxPathList};

    use super::{
        CompiledFilesystemSandbox, SandboxAccess, SandboxError, authorize_path,
        compile_filesystem_sandbox,
    };

    #[test]
    fn authorize_path_rejects_relative_path_with_distinct_error() {
        let sandbox = CompiledFilesystemSandbox::default();
        let err = authorize_path(
            Some(&sandbox),
            SandboxAccess::Read,
            Path::new("relative/path"),
        )
        .expect_err("relative path should be rejected");
        assert!(matches!(err, SandboxError::NotAbsolute { .. }));
        let facts = err.facts();
        assert!(facts.iter().any(|(key, _)| *key == "path"));
        assert!(facts.iter().any(|(key, _)| *key == "access"));
        assert!(facts.iter().any(|(key, value)| {
            *key == "reason" && value.as_str() == Some("path_not_absolute")
        }));
    }

    #[test]
    fn missing_allow_list_defaults_to_allow_all() {
        let tempdir = tempfile::tempdir().unwrap();
        let nested = tempdir.path().join("nested");
        std::fs::create_dir_all(&nested).unwrap();

        let sandbox = FilesystemSandbox {
            read: SandboxPathList {
                allow: None,
                deny: vec![nested.display().to_string()],
            },
            ..Default::default()
        };
        let compiled = compile_filesystem_sandbox(&sandbox).unwrap();

        assert!(
            authorize_path(
                Some(&compiled),
                SandboxAccess::Read,
                &tempdir.path().join("allowed.txt"),
            )
            .is_ok()
        );
        let denied = authorize_path(
            Some(&compiled),
            SandboxAccess::Read,
            &nested.join("blocked.txt"),
        )
        .unwrap_err();
        let facts = denied.facts();
        assert!(facts.iter().any(|(key, _)| *key == "path"));
        assert!(
            facts
                .iter()
                .any(|(key, value)| { *key == "access" && value.as_str() == Some("read") })
        );
        assert!(facts.iter().any(|(key, _)| *key == "sandbox_rule"));
    }

    #[test]
    fn explicit_empty_allow_list_denies_all_paths() {
        let tempdir = tempfile::tempdir().unwrap();
        std::fs::create_dir_all(tempdir.path()).unwrap();

        let sandbox = FilesystemSandbox {
            read: SandboxPathList {
                allow: Some(Vec::new()),
                deny: Vec::new(),
            },
            ..Default::default()
        };
        let compiled = compile_filesystem_sandbox(&sandbox).unwrap();

        let err = authorize_path(
            Some(&compiled),
            SandboxAccess::Read,
            &tempdir.path().join("blocked.txt"),
        )
        .expect_err("an explicit empty allow list must deny access");
        assert!(err.to_string().contains("outside the configured sandbox"));
    }

    #[test]
    fn non_empty_allow_list_requires_membership() {
        let tempdir = tempfile::tempdir().unwrap();
        let allowed = tempdir.path().join("allowed");
        let denied = tempdir.path().join("denied");
        std::fs::create_dir_all(&allowed).unwrap();
        std::fs::create_dir_all(&denied).unwrap();

        let sandbox = FilesystemSandbox {
            write: SandboxPathList {
                allow: Some(vec![allowed.display().to_string()]),
                deny: Vec::new(),
            },
            ..Default::default()
        };
        let compiled = compile_filesystem_sandbox(&sandbox).unwrap();

        assert!(
            authorize_path(
                Some(&compiled),
                SandboxAccess::Write,
                &allowed.join("ok.txt"),
            )
            .is_ok()
        );
        assert!(
            authorize_path(
                Some(&compiled),
                SandboxAccess::Write,
                &denied.join("nope.txt"),
            )
            .is_err()
        );
    }

    #[cfg(unix)]
    #[test]
    fn symlink_loop_is_denied_during_sandbox_configuration_and_authorization() {
        let temp = tempfile::tempdir().unwrap();
        let first = temp.path().join("first");
        let second = temp.path().join("second");
        std::os::unix::fs::symlink("second", &first).unwrap();
        std::os::unix::fs::symlink("first", &second).unwrap();

        let config = FilesystemSandbox {
            write: SandboxPathList {
                allow: Some(vec![first.display().to_string()]),
                deny: Vec::new(),
            },
            ..Default::default()
        };
        let error = compile_filesystem_sandbox(&config).unwrap_err();
        assert!(matches!(error, SandboxError::Denied { .. }));
        assert!(error.to_string().contains("sandbox write.allow"));

        let mut config = config;
        config.write.allow = Some(vec![temp.path().display().to_string()]);
        let compiled = compile_filesystem_sandbox(&config).unwrap();
        for path in [first.clone(), first.join("missing/child")] {
            let error = authorize_path(Some(&compiled), SandboxAccess::Write, &path).unwrap_err();
            assert!(matches!(error, SandboxError::Denied { .. }));
            assert!(error.to_string().contains("unable to canonicalize"));
        }
        assert!(
            authorize_path(
                Some(&compiled),
                SandboxAccess::Write,
                &temp.path().join("missing/child")
            )
            .is_ok()
        );
    }

    #[cfg(windows)]
    #[test]
    fn windows_paths_compare_case_insensitively() {
        let tempdir = tempfile::tempdir().unwrap();
        let sandbox = FilesystemSandbox {
            read: SandboxPathList {
                allow: Some(vec![tempdir.path().display().to_string().to_uppercase()]),
                deny: Vec::new(),
            },
            ..Default::default()
        };
        let compiled = compile_filesystem_sandbox(&sandbox).unwrap();

        assert!(
            authorize_path(
                Some(&compiled),
                SandboxAccess::Read,
                &tempdir.path().join("artifact.txt"),
            )
            .is_ok()
        );
    }
}
