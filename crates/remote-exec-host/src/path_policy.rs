//! Native endpoint path syntax; remote paths are opaque to the broker.

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum PathStyle {
    Posix,
    Windows,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct PathPolicy {
    style: PathStyle,
}

impl PathPolicy {
    pub(crate) fn is_absolute(self, raw: &str) -> bool {
        match self.style {
            PathStyle::Posix => raw.starts_with('/'),
            PathStyle::Windows => {
                let bytes = raw.as_bytes();
                (bytes.len() >= 3
                    && bytes[0].is_ascii_alphabetic()
                    && bytes[1] == b':'
                    && (bytes[2] == b'\\' || bytes[2] == b'/'))
                    || raw.starts_with(r"\\")
                    || raw.starts_with("//")
                    || starts_with_drive_prefix(raw)
            }
        }
    }

    pub(crate) fn normalize_for_system(self, raw: &str) -> String {
        match self.style {
            PathStyle::Posix => raw.to_string(),
            PathStyle::Windows => translate_windows_posix_drive_path(raw)
                .unwrap_or_else(|| normalize_windows_separators(raw)),
        }
    }
}

pub(crate) fn linux_path_policy() -> PathPolicy {
    PathPolicy {
        style: PathStyle::Posix,
    }
}

pub(crate) fn windows_path_policy() -> PathPolicy {
    PathPolicy {
        style: PathStyle::Windows,
    }
}

pub(crate) fn host_policy() -> PathPolicy {
    if cfg!(windows) {
        windows_path_policy()
    } else {
        linux_path_policy()
    }
}

fn split_windows_prefix(raw: &str) -> (&str, &str) {
    let bytes = raw.as_bytes();
    if bytes.len() >= 2 && bytes[0].is_ascii_alphabetic() && bytes[1] == b':' {
        return (&raw[..2], &raw[2..]);
    }
    if raw.starts_with(r"\\") || raw.starts_with("//") {
        return (&raw[..2], &raw[2..]);
    }
    ("", raw)
}

fn starts_with_drive_prefix(raw: &str) -> bool {
    let bytes = raw.as_bytes();
    if bytes.len() >= 2
        && bytes[0] == b'/'
        && bytes[1].is_ascii_alphabetic()
        && (bytes.len() == 2 || bytes[2] == b'/')
    {
        return true;
    }

    let Some(rest) = raw
        .get(.."/cygdrive/".len())
        .filter(|prefix| prefix.eq_ignore_ascii_case("/cygdrive/"))
        .map(|_| &raw["/cygdrive/".len()..])
    else {
        return false;
    };

    let rest_bytes = rest.as_bytes();
    !rest_bytes.is_empty()
        && rest_bytes[0].is_ascii_alphabetic()
        && (rest_bytes.len() == 1 || rest_bytes[1] == b'/')
}

fn translate_windows_posix_drive_path(raw: &str) -> Option<String> {
    let bytes = raw.as_bytes();
    if bytes.len() >= 2
        && bytes[0] == b'/'
        && bytes[1].is_ascii_alphabetic()
        && (bytes.len() == 2 || bytes[2] == b'/')
    {
        return Some(build_windows_drive_path(
            bytes[1] as char,
            raw.get(2..).unwrap_or_default(),
        ));
    }

    if !starts_with_drive_prefix(raw) {
        return None;
    }

    Some(build_windows_drive_path(
        raw.as_bytes()["/cygdrive/".len()] as char,
        raw.get("/cygdrive/".len() + 1..).unwrap_or_default(),
    ))
}

fn build_windows_drive_path(drive: char, rest: &str) -> String {
    let tail = rest.trim_start_matches(['/', '\\']);
    if tail.is_empty() {
        format!("{}:\\", drive.to_ascii_uppercase())
    } else {
        format!(
            "{}:\\{}",
            drive.to_ascii_uppercase(),
            normalize_windows_path_chars(tail)
        )
    }
}

fn normalize_windows_path_chars(raw: &str) -> String {
    raw.chars()
        .map(|ch| match ch {
            '/' | '\\' => '\\',
            other => other,
        })
        .collect()
}

fn normalize_windows_separators(raw: &str) -> String {
    let (prefix, rest) = split_windows_prefix(raw);
    let normalized_prefix = normalize_windows_path_chars(prefix);
    let normalized_rest = normalize_windows_path_chars(rest);
    format!("{normalized_prefix}{normalized_rest}")
}

#[cfg(test)]
mod tests {
    use super::{PathPolicy, linux_path_policy, windows_path_policy};
    use serde::Deserialize;
    use std::sync::OnceLock;

    #[derive(Deserialize)]
    struct Contracts {
        is_absolute: Vec<AbsoluteCase>,
        normalize_for_system: Vec<NormalizeCase>,
    }

    #[derive(Deserialize)]
    struct AbsoluteCase {
        name: String,
        style: String,
        raw: String,
        expected: bool,
    }

    #[derive(Deserialize)]
    struct NormalizeCase {
        name: String,
        style: String,
        raw: String,
        expected: String,
    }

    fn contracts() -> &'static Contracts {
        static CONTRACTS: OnceLock<Contracts> = OnceLock::new();
        CONTRACTS.get_or_init(|| {
            serde_json::from_str(include_str!(
                "../../../tests/contracts/path_policy_cases.json"
            ))
            .expect("valid shared Rust/C++ path contracts")
        })
    }

    fn policy(style: &str) -> PathPolicy {
        match style {
            "posix" => linux_path_policy(),
            "windows" => windows_path_policy(),
            other => panic!("unknown path policy style `{other}`"),
        }
    }

    #[test]
    fn shared_path_policy_absolute_cases_match() {
        for case in &contracts().is_absolute {
            assert_eq!(
                policy(&case.style).is_absolute(&case.raw),
                case.expected,
                "{}",
                case.name
            );
        }
    }

    #[test]
    fn shared_path_policy_normalization_cases_match() {
        for case in &contracts().normalize_for_system {
            assert_eq!(
                policy(&case.style).normalize_for_system(&case.raw),
                case.expected,
                "{}",
                case.name
            );
        }
    }
}
