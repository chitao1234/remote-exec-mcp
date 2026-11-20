use std::path::{Path, PathBuf};
use std::time::Duration;

use anyhow::Context;
use remote_exec_proto::sandbox::FilesystemSandbox;
use remote_exec_proto::transfer::TransferLimits;
use serde::Deserialize;

mod environment;
mod yield_time;

pub use environment::ProcessEnvironment;
pub use yield_time::{YieldTimeConfig, YieldTimeOperation, YieldTimeOperationConfig};

pub const DEFAULT_MAX_OPEN_SESSIONS: usize = 64;
pub const DEFAULT_EXEC_REPLAY_WINDOW_BYTES: u64 = 16 * 1024 * 1024;
pub const DEFAULT_MEMORY_EXEC_REPLAY_WINDOW_BYTES: u64 = 256 * 1024;
pub const DEFAULT_EXEC_REPLAY_TOTAL_BYTES: u64 = 1024 * 1024 * 1024;
pub const DEFAULT_TRANSCRIPT_PER_SESSION_BYTES: u64 = 16 * 1024 * 1024;
pub const DEFAULT_TRANSCRIPT_MAX_ENTRIES: usize = 64;
pub const DEFAULT_TRANSCRIPT_TOTAL_BYTES: u64 = 1024 * 1024 * 1024;

/// Daemon-side exec replay window.
///
/// The replay log covers output produced while no consumer is attached. It is
/// bounded by the per-source window and source capacity, and it is not durable
/// across a daemon restart. `total_bytes` checks that configuration's output
/// budget at startup; it excludes metadata and filesystem overhead.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum ExecReplayStorage {
    #[default]
    File,
    Memory,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ExecReplayConfig {
    pub storage: ExecReplayStorage,
    pub dir: PathBuf,
    pub window_bytes: u64,
    pub total_bytes: u64,
}

impl Default for ExecReplayConfig {
    fn default() -> Self {
        Self {
            storage: ExecReplayStorage::File,
            dir: default_exec_replay_dir(),
            window_bytes: DEFAULT_EXEC_REPLAY_WINDOW_BYTES,
            total_bytes: DEFAULT_EXEC_REPLAY_TOTAL_BYTES,
        }
    }
}

impl ExecReplayConfig {
    pub fn validate(&self, max_open_sessions: usize) -> anyhow::Result<()> {
        if self.storage == ExecReplayStorage::File {
            anyhow::ensure!(
                !self.dir.as_os_str().is_empty(),
                "exec_replay.dir must not be empty"
            );
        }
        anyhow::ensure!(
            self.window_bytes > 0,
            "exec_replay.window_bytes must be greater than zero"
        );
        anyhow::ensure!(
            self.total_bytes > 0,
            "exec_replay.total_bytes must be greater than zero"
        );
        let sources = u64::try_from(max_open_sessions).context("max_open_sessions is too large")?;
        anyhow::ensure!(
            sources <= self.total_bytes / self.window_bytes,
            "exec_replay.window_bytes * max_open_sessions must not exceed exec_replay.total_bytes"
        );
        Ok(())
    }
}

#[derive(Deserialize)]
#[serde(default)]
struct ExecReplayConfigInput {
    storage: ExecReplayStorage,
    dir: PathBuf,
    window_bytes: Option<u64>,
    total_bytes: u64,
}

impl Default for ExecReplayConfigInput {
    fn default() -> Self {
        Self {
            storage: ExecReplayStorage::File,
            dir: default_exec_replay_dir(),
            window_bytes: None,
            total_bytes: DEFAULT_EXEC_REPLAY_TOTAL_BYTES,
        }
    }
}

impl<'de> Deserialize<'de> for ExecReplayConfig {
    fn deserialize<D>(deserializer: D) -> Result<Self, D::Error>
    where
        D: serde::Deserializer<'de>,
    {
        let input = ExecReplayConfigInput::deserialize(deserializer)?;
        let default_window = match input.storage {
            ExecReplayStorage::File => DEFAULT_EXEC_REPLAY_WINDOW_BYTES,
            ExecReplayStorage::Memory => DEFAULT_MEMORY_EXEC_REPLAY_WINDOW_BYTES,
        };
        Ok(Self {
            storage: input.storage,
            dir: input.dir,
            window_bytes: input.window_bytes.unwrap_or(default_window),
            total_bytes: input.total_bytes,
        })
    }
}

fn default_exec_replay_dir() -> PathBuf {
    state_root()
        .map(|root| root.join("replay"))
        .unwrap_or_else(|| std::env::temp_dir().join("remote-exec").join("replay"))
}

#[derive(Deserialize)]
#[serde(untagged)]
enum DurationValue {
    Text(String),
    Seconds(u64),
}

pub(crate) fn deserialize_duration<'de, D>(deserializer: D) -> Result<Duration, D::Error>
where
    D: serde::Deserializer<'de>,
{
    let value = DurationValue::deserialize(deserializer)?;
    match value {
        DurationValue::Seconds(seconds) => Ok(Duration::from_secs(seconds)),
        DurationValue::Text(text) => parse_duration(&text).ok_or_else(|| {
            serde::de::Error::custom(format!(
                "invalid duration `{text}`; use a number of seconds or a value like `30s`, `15m`, `24h`"
            ))
        }),
    }
}

pub(crate) fn parse_duration(text: &str) -> Option<Duration> {
    let text = text.trim();
    if text.is_empty() {
        return None;
    }
    let (number, unit) = text.split_at(
        text.find(|ch: char| !ch.is_ascii_digit())
            .unwrap_or(text.len()),
    );
    let value: u64 = number.parse().ok()?;
    let multiplier_ms = match unit.trim() {
        "" | "s" => 1_000,
        "ms" => 1,
        "m" => 60_000,
        "h" => 3_600_000,
        "d" => 86_400_000,
        _ => return None,
    };
    Some(Duration::from_millis(value.checked_mul(multiplier_ms)?))
}

pub fn state_root() -> Option<PathBuf> {
    #[cfg(windows)]
    {
        std::env::var_os("LOCALAPPDATA")
            .or_else(|| std::env::var_os("APPDATA"))
            .map(|root| PathBuf::from(root).join("remote-exec"))
    }
    #[cfg(not(windows))]
    {
        std::env::var_os("XDG_STATE_HOME")
            .map(PathBuf::from)
            .or_else(|| {
                std::env::var_os("HOME").map(|home| PathBuf::from(home).join(".local/state"))
            })
            .map(|root| root.join("remote-exec"))
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WindowsPtyBackendOverride {
    PortablePty,
    Winpty,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum PtyMode {
    #[default]
    Auto,
    Conpty,
    Winpty,
    None,
}

#[derive(Debug, Clone)]
pub struct HostRuntimeConfig {
    pub target: String,
    pub daemon_id: String,
    pub default_workdir: PathBuf,
    pub windows_posix_root: Option<PathBuf>,
    pub sandbox: Option<FilesystemSandbox>,
    pub enable_transfer_compression: bool,
    pub transfer_limits: TransferLimits,
    pub max_open_sessions: usize,
    pub allow_login_shell: bool,
    pub allow_exec: bool,
    pub allow_apply_patch: bool,
    pub pty: PtyMode,
    pub default_shell: Option<String>,
    pub yield_time: YieldTimeConfig,
    pub exec_replay: ExecReplayConfig,
    pub port_forward_limits: HostPortForwardLimits,
    pub experimental_apply_patch_target_encoding_autodetect: bool,
    pub process_environment: ProcessEnvironment,
}

#[derive(Debug, Clone, Copy)]
pub struct HostRuntimeConfigValidation {
    default_workdir_field: &'static str,
}

impl HostRuntimeConfigValidation {
    pub const fn new(default_workdir_field: &'static str) -> Self {
        Self {
            default_workdir_field,
        }
    }
}

impl Default for HostRuntimeConfigValidation {
    fn default() -> Self {
        Self::new("default_workdir")
    }
}

#[derive(Debug, Clone, Copy)]
pub struct HostRuntimeConfigSource<'a> {
    pub target: &'a str,
    pub daemon_id: &'a str,
    pub default_workdir: &'a Path,
    pub windows_posix_root: Option<&'a Path>,
    pub sandbox: Option<&'a FilesystemSandbox>,
    pub enable_transfer_compression: bool,
    pub transfer_limits: TransferLimits,
    pub max_open_sessions: usize,
    pub allow_login_shell: bool,
    pub allow_exec: bool,
    pub allow_apply_patch: bool,
    pub pty: PtyMode,
    pub default_shell: Option<&'a str>,
    pub yield_time: YieldTimeConfig,
    pub exec_replay: &'a ExecReplayConfig,
    pub port_forward_limits: HostPortForwardLimits,
    pub experimental_apply_patch_target_encoding_autodetect: bool,
    pub process_environment: &'a ProcessEnvironment,
}

impl HostRuntimeConfigSource<'_> {
    pub fn into_config(self) -> HostRuntimeConfig {
        HostRuntimeConfig {
            target: self.target.to_string(),
            daemon_id: self.daemon_id.to_string(),
            default_workdir: self.default_workdir.to_path_buf(),
            windows_posix_root: self.windows_posix_root.map(Path::to_path_buf),
            sandbox: self.sandbox.cloned(),
            enable_transfer_compression: self.enable_transfer_compression,
            transfer_limits: self.transfer_limits,
            max_open_sessions: self.max_open_sessions,
            allow_login_shell: self.allow_login_shell,
            allow_exec: self.allow_exec,
            allow_apply_patch: self.allow_apply_patch,
            pty: self.pty,
            default_shell: self.default_shell.map(str::to_string),
            yield_time: self.yield_time,
            exec_replay: self.exec_replay.clone(),
            port_forward_limits: self.port_forward_limits,
            experimental_apply_patch_target_encoding_autodetect: self
                .experimental_apply_patch_target_encoding_autodetect,
            process_environment: self.process_environment.clone(),
        }
    }

    pub fn validate_with(self, validation: HostRuntimeConfigValidation) -> anyhow::Result<()> {
        let windows_posix_root = self.windows_posix_root;
        #[cfg(windows)]
        let normalized_root = windows_posix_root
            .map(normalize_windows_posix_root)
            .transpose()?;
        #[cfg(windows)]
        let windows_posix_root = normalized_root.as_deref();
        validate_existing_directory(
            &normalize_configured_workdir(self.default_workdir, windows_posix_root),
            validation.default_workdir_field,
        )?;
        self.yield_time.validate()?;
        self.transfer_limits.validate()?;
        anyhow::ensure!(
            self.max_open_sessions > 0,
            "max_open_sessions must be greater than zero"
        );
        self.exec_replay.validate(self.max_open_sessions)?;
        self.port_forward_limits.validate()?;
        Ok(())
    }
}

#[derive(Debug, Clone, Copy, Deserialize)]
#[serde(default)]
pub struct HostPortForwardLimits {
    pub max_udp_binds: usize,
    pub max_active_tcp_streams: usize,
    pub connect_timeout_ms: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct HostPortForwardCapacityLimits {
    pub max_udp_binds: usize,
    pub max_active_tcp_streams: usize,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct HostPortForwardTimeouts {
    pub connect_timeout_ms: u64,
}

impl Default for HostPortForwardLimits {
    fn default() -> Self {
        Self {
            max_udp_binds: 64,
            max_active_tcp_streams: 1024,
            connect_timeout_ms: 10_000,
        }
    }
}

impl HostPortForwardLimits {
    pub fn capacity(self) -> HostPortForwardCapacityLimits {
        HostPortForwardCapacityLimits {
            max_udp_binds: self.max_udp_binds,
            max_active_tcp_streams: self.max_active_tcp_streams,
        }
    }

    pub fn timeouts(self) -> HostPortForwardTimeouts {
        HostPortForwardTimeouts {
            connect_timeout_ms: self.connect_timeout_ms,
        }
    }

    pub fn validate(&self) -> anyhow::Result<()> {
        self.capacity().validate()?;
        self.timeouts().validate()?;
        Ok(())
    }
}

impl HostPortForwardCapacityLimits {
    pub fn validate(&self) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.max_udp_binds > 0,
            "port_forward_limits.max_udp_binds must be greater than zero"
        );
        anyhow::ensure!(
            self.max_active_tcp_streams > 0,
            "port_forward_limits.max_active_tcp_streams must be greater than zero"
        );
        Ok(())
    }
}

impl HostPortForwardTimeouts {
    pub fn connect_timeout(self) -> Duration {
        Duration::from_millis(self.connect_timeout_ms)
    }

    pub fn validate(&self) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.connect_timeout_ms > 0,
            "port_forward_limits.connect_timeout_ms must be greater than zero"
        );
        Ok(())
    }
}

impl HostRuntimeConfig {
    pub fn from_source(source: HostRuntimeConfigSource<'_>) -> Self {
        source.into_config()
    }

    fn as_source(&self) -> HostRuntimeConfigSource<'_> {
        HostRuntimeConfigSource {
            target: &self.target,
            daemon_id: &self.daemon_id,
            default_workdir: &self.default_workdir,
            windows_posix_root: self.windows_posix_root.as_deref(),
            sandbox: self.sandbox.as_ref(),
            enable_transfer_compression: self.enable_transfer_compression,
            transfer_limits: self.transfer_limits,
            max_open_sessions: self.max_open_sessions,
            allow_login_shell: self.allow_login_shell,
            allow_exec: self.allow_exec,
            allow_apply_patch: self.allow_apply_patch,
            pty: self.pty,
            default_shell: self.default_shell.as_deref(),
            yield_time: self.yield_time,
            exec_replay: &self.exec_replay,
            port_forward_limits: self.port_forward_limits,
            experimental_apply_patch_target_encoding_autodetect: self
                .experimental_apply_patch_target_encoding_autodetect,
            process_environment: &self.process_environment,
        }
    }

    pub fn into_normalized_validated(self) -> anyhow::Result<Self> {
        self.into_normalized_validated_with(HostRuntimeConfigValidation::default())
    }

    pub fn into_normalized_validated_with(
        mut self,
        validation: HostRuntimeConfigValidation,
    ) -> anyhow::Result<Self> {
        normalize_configured_paths(&mut self.default_workdir, &mut self.windows_posix_root)?;
        self.validate_with(validation)?;
        Ok(self)
    }

    pub fn validate(&self) -> anyhow::Result<()> {
        self.validate_with(HostRuntimeConfigValidation::default())
    }

    pub fn validate_with(&self, validation: HostRuntimeConfigValidation) -> anyhow::Result<()> {
        self.as_source().validate_with(validation)
    }
}

pub fn normalize_configured_paths(
    workdir: &mut PathBuf,
    windows_posix_root: &mut Option<PathBuf>,
) -> anyhow::Result<()> {
    #[cfg(windows)]
    if let Some(root) = windows_posix_root {
        *root = normalize_windows_posix_root(root)?;
    }
    *workdir = normalize_configured_workdir(workdir, windows_posix_root.as_deref());
    Ok(())
}

#[cfg(windows)]
fn normalize_windows_posix_root(root: &Path) -> anyhow::Result<PathBuf> {
    crate::host_path::resolve_absolute_input_path(&root.to_string_lossy(), None)
        .context("windows_posix_root must be an absolute path")
}

fn normalize_configured_workdir(path: &Path, windows_posix_root: Option<&Path>) -> PathBuf {
    crate::host_path::resolve_absolute_input_path(&path.to_string_lossy(), windows_posix_root)
        .unwrap_or_else(|| path.to_path_buf())
}

pub fn validate_existing_directory(path: &Path, field_name: &str) -> anyhow::Result<()> {
    let metadata = std::fs::metadata(path)
        .with_context(|| format!("{field_name} `{}` does not exist", path.display()))?;
    anyhow::ensure!(
        metadata.is_dir(),
        "{field_name} `{}` must be a directory",
        path.display()
    );
    Ok(())
}

#[cfg(test)]
mod replay_budget_tests {
    use super::ExecReplayConfig;

    #[test]
    fn replay_budget_rejects_a_product_that_would_overflow() {
        let config = ExecReplayConfig {
            window_bytes: u64::MAX,
            total_bytes: u64::MAX,
            ..ExecReplayConfig::default()
        };
        assert!(config.validate(1).is_ok());
        assert!(config.validate(2).is_err());
    }
}
