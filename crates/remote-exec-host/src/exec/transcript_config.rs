use std::path::PathBuf;
use std::time::Duration;

#[derive(Debug, Clone, PartialEq, Eq, serde::Deserialize)]
#[serde(default)]
pub struct TranscriptConfig {
    pub enabled: bool,
    pub dir: PathBuf,
    pub per_session_bytes: u64,
    pub max_entries: usize,
    pub total_bytes: u64,
    #[serde(deserialize_with = "crate::config::deserialize_duration")]
    pub ttl: Duration,
}

impl Default for TranscriptConfig {
    fn default() -> Self {
        Self {
            enabled: true,
            dir: crate::config::state_root()
                .map(|root| root.join("transcripts"))
                .unwrap_or_else(|| std::env::temp_dir().join("remote-exec").join("transcripts")),
            per_session_bytes: crate::config::DEFAULT_TRANSCRIPT_PER_SESSION_BYTES,
            max_entries: crate::config::DEFAULT_TRANSCRIPT_MAX_ENTRIES,
            total_bytes: crate::config::DEFAULT_TRANSCRIPT_TOTAL_BYTES,
            ttl: Duration::from_secs(24 * 60 * 60),
        }
    }
}

impl TranscriptConfig {
    pub fn validate(&self) -> anyhow::Result<()> {
        if !self.enabled {
            return Ok(());
        }
        anyhow::ensure!(
            !self.dir.as_os_str().is_empty(),
            "exec_output.dir must not be empty"
        );
        anyhow::ensure!(
            self.max_entries > 0,
            "exec_output.max_entries must be greater than zero"
        );
        anyhow::ensure!(
            self.per_session_bytes > 0,
            "exec_output.per_session_bytes must be greater than zero"
        );
        anyhow::ensure!(
            self.total_bytes > 0,
            "exec_output.total_bytes must be greater than zero"
        );
        anyhow::ensure!(
            !self.ttl.is_zero(),
            "exec_output.ttl must be greater than zero"
        );
        Ok(())
    }
}
