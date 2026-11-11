use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Default, Deserialize, Serialize, PartialEq, Eq)]
pub struct FilesystemSandbox {
    #[serde(default)]
    pub exec_cwd: SandboxPathList,
    #[serde(default)]
    pub read: SandboxPathList,
    #[serde(default)]
    pub write: SandboxPathList,
}

#[derive(Debug, Clone, Default, Deserialize, Serialize, PartialEq, Eq)]
pub struct SandboxPathList {
    /// `None` when `allow` is absent, which keeps the legacy allow-all behavior.
    /// `Some(vec![])` is an explicit empty allow list and denies every path.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub allow: Option<Vec<String>>,
    #[serde(default)]
    pub deny: Vec<String>,
}

#[cfg(test)]
mod tests {
    use super::SandboxPathList;

    #[test]
    fn missing_allow_differs_from_explicit_empty_allow() {
        let missing: SandboxPathList = serde_json::from_str(r#"{"deny":["/blocked"]}"#).unwrap();
        assert_eq!(missing.allow, None);

        let empty: SandboxPathList = serde_json::from_str(r#"{"allow":[],"deny":[]}"#).unwrap();
        assert_eq!(empty.allow, Some(Vec::new()));
    }
}
