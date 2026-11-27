use std::path::{Component, Path, PathBuf};

/// Diagnostic text only; escaped native bytes must never be used for I/O.
pub(crate) fn display_path(path: &Path) -> std::borrow::Cow<'_, str> {
    match path.to_str() {
        Some(text) => std::borrow::Cow::Borrowed(text),
        None => std::borrow::Cow::Owned(format!("{path:?}")),
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ResolvedHostPath {
    path: PathBuf,
}

impl ResolvedHostPath {
    pub fn new(path: PathBuf) -> Self {
        Self { path }
    }

    pub fn path(&self) -> &Path {
        &self.path
    }

    pub fn into_path_buf(self) -> PathBuf {
        self.path
    }
}

pub(crate) fn lexical_normalize(path: &Path) -> PathBuf {
    let mut normalized = PathBuf::new();
    for component in path.components() {
        match component {
            Component::CurDir => {}
            Component::ParentDir => {
                let _ = normalized.pop();
            }
            other => normalized.push(other.as_os_str()),
        }
    }
    normalized
}

pub fn resolve_absolute_input_path(
    raw: &str,
    windows_posix_root: Option<&Path>,
) -> Option<PathBuf> {
    let path = resolve_path_text(raw, windows_posix_root);
    path.is_absolute().then_some(path)
}

pub fn resolve_input_path(base: &Path, raw: &str, windows_posix_root: Option<&Path>) -> PathBuf {
    let path = resolve_path_text(raw, windows_posix_root);
    if path.is_absolute() {
        path
    } else {
        base.join(path)
    }
}

pub fn resolve_input_path_for_operation(
    base: &Path,
    raw: &str,
    windows_posix_root: Option<&Path>,
) -> ResolvedHostPath {
    ResolvedHostPath::new(lexical_normalize(&resolve_input_path(
        base,
        raw,
        windows_posix_root,
    )))
}

pub fn resolve_path_text_for_operation(
    raw: &str,
    windows_posix_root: Option<&Path>,
) -> ResolvedHostPath {
    ResolvedHostPath::new(resolve_path_text(raw, windows_posix_root))
}

#[cfg(not(windows))]
fn resolve_path_text(raw: &str, _windows_posix_root: Option<&Path>) -> PathBuf {
    PathBuf::from(raw)
}

#[cfg(windows)]
fn resolve_path_text(raw: &str, windows_posix_root: Option<&Path>) -> PathBuf {
    if let Some(path) = windows_drive_alias(raw) {
        return path;
    }
    if let Some(root) =
        windows_posix_root.filter(|_| raw.starts_with('/') && !raw.starts_with("//"))
    {
        let tail = raw[1..].replace('/', "\\");
        return if tail.is_empty() {
            root.to_path_buf()
        } else {
            root.join(tail)
        };
    }
    PathBuf::from(raw.replace('/', "\\"))
}

#[cfg(windows)]
fn windows_drive_alias(raw: &str) -> Option<PathBuf> {
    const CYGDRIVE_PREFIX: &str = "/cygdrive/";
    let drive_path = if raw
        .get(..CYGDRIVE_PREFIX.len())
        .is_some_and(|prefix| prefix.eq_ignore_ascii_case(CYGDRIVE_PREFIX))
    {
        &raw[CYGDRIVE_PREFIX.len()..]
    } else {
        raw.strip_prefix('/')?
    };
    let drive = *drive_path.as_bytes().first()?;
    if !drive.is_ascii_alphabetic() || (drive_path.len() > 1 && !drive_path[1..].starts_with('/')) {
        return None;
    }
    let tail = drive_path[1..]
        .trim_start_matches(['/', '\\'])
        .replace('/', "\\");
    Some(PathBuf::from(format!(
        "{}:\\{tail}",
        drive.to_ascii_uppercase() as char
    )))
}

#[cfg(windows)]
pub fn shell_uses_windows_posix_root(shell: &str, windows_posix_root: Option<&Path>) -> bool {
    let Some(root) = windows_posix_root else {
        return false;
    };

    let resolved = resolve_absolute_input_path(shell, Some(root)).unwrap_or_else(|| shell.into());
    crate::path_compare::path_has_prefix(&resolved, root)
}

#[cfg(not(windows))]
pub fn shell_uses_windows_posix_root(_shell: &str, _windows_posix_root: Option<&Path>) -> bool {
    false
}

#[cfg(test)]
#[test]
fn shared_native_input_paths() {
    let cases: serde_json::Value = serde_json::from_str(include_str!(
        "../../../tests/contracts/path_policy_cases.json"
    ))
    .unwrap();
    let platform = if cfg!(windows) { "windows" } else { "posix" };
    for case in cases["is_absolute"].as_array().unwrap() {
        if case["style"] == platform {
            let raw = case["raw"].as_str().unwrap();
            assert_eq!(
                resolve_absolute_input_path(raw, None).is_some(),
                case["expected"].as_bool().unwrap(),
                "{}",
                case["name"]
            );
        }
    }
    for case in cases["normalize_for_system"].as_array().unwrap() {
        if case["style"] == platform {
            let raw = case["raw"].as_str().unwrap();
            assert_eq!(
                resolve_path_text(raw, None).to_str().unwrap(),
                case["expected"].as_str().unwrap(),
                "{}",
                case["name"]
            );
        }
    }
}

#[cfg(all(test, windows))]
mod tests {
    use super::{resolve_absolute_input_path, resolve_input_path, shell_uses_windows_posix_root};

    #[test]
    fn synthetic_windows_posix_root_treats_single_slash_paths_as_absolute() {
        let root = std::path::Path::new(r"C:\msys64");
        assert!(resolve_absolute_input_path("/usr/bin/bash", Some(root)).is_some());
        assert!(resolve_absolute_input_path("/", Some(root)).is_some());
        assert!(resolve_absolute_input_path("/usr/bin/bash", None).is_none());
    }

    #[test]
    fn synthetic_windows_posix_root_resolves_under_configured_root() {
        let root = std::path::Path::new(r"C:\msys64");
        assert_eq!(
            resolve_absolute_input_path("/usr/bin/bash", Some(root)).unwrap(),
            std::path::PathBuf::from(r"C:\msys64\usr\bin\bash")
        );
        assert_eq!(
            resolve_absolute_input_path("/", Some(root)).unwrap(),
            std::path::PathBuf::from(r"C:\msys64")
        );
    }

    #[test]
    fn relative_paths_still_resolve_from_the_base_directory() {
        let root = std::path::Path::new(r"C:\msys64");
        assert_eq!(
            resolve_input_path(std::path::Path::new(r"C:\work"), "src/main.rs", Some(root)),
            std::path::PathBuf::from(r"C:\work\src\main.rs")
        );
    }

    #[test]
    fn shell_uses_windows_posix_root_matches_boundaries_case_insensitively() {
        let root = std::path::Path::new(r"C:\msys64");
        assert!(shell_uses_windows_posix_root(
            r"C:\MSYS64\usr\bin\zsh.exe",
            Some(root)
        ));
        assert!(!shell_uses_windows_posix_root(
            r"C:\msys64-tools\usr\bin\zsh.exe",
            Some(root)
        ));
    }
}
