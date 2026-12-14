use std::net::SocketAddr;
use std::ops::Deref;
use std::path::PathBuf;

use anyhow::Context;
use remote_exec_host::HostRuntimeConfig;
use remote_exec_proto::sandbox::FilesystemSandbox;
use remote_exec_proto::transfer::TransferLimits;
use remote_exec_util::toml_config::set_top_level_string;
use serde::Deserialize;

#[cfg(test)]
mod tests;

pub use remote_exec_host::{
    ExecReplayConfig, HostPortForwardLimits, ProcessEnvironment, PtyMode,
    WindowsPtyBackendOverride, YieldTimeConfig, YieldTimeOperation, YieldTimeOperationConfig,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum DaemonTransport {
    #[default]
    Tls,
    Http,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum DaemonConnectionMode {
    #[default]
    Listen,
    Reverse,
}

#[derive(Debug, Clone, Deserialize)]
pub struct DaemonConfig {
    pub target: String,
    /// Stable daemon identity advertised in `Welcome`. If omitted, import the
    /// provisioned TLS certificate UUID or generate a UUID, then persist on load.
    #[serde(default)]
    pub daemon_id: Option<String>,
    /// Dedicated daemon state directory. Defaults to a path derived from
    /// `daemon_id`.
    #[serde(default)]
    pub state_dir: Option<PathBuf>,
    #[serde(default = "default_daemon_listen")]
    pub listen: SocketAddr,
    #[serde(default)]
    pub connection_mode: DaemonConnectionMode,
    #[serde(default)]
    pub reverse: Option<ReverseConnectionConfig>,
    pub default_workdir: PathBuf,
    #[serde(default)]
    pub windows_posix_root: Option<PathBuf>,
    #[serde(default)]
    pub transport: DaemonTransport,
    #[serde(default)]
    pub sandbox: Option<FilesystemSandbox>,
    #[serde(default = "default_enable_transfer_compression")]
    pub enable_transfer_compression: bool,
    #[serde(default)]
    pub transfer_limits: TransferLimits,
    #[serde(default = "default_max_open_sessions")]
    pub max_open_sessions: usize,
    #[serde(default = "default_allow_login_shell")]
    pub allow_login_shell: bool,
    #[serde(default = "default_allow_exec")]
    pub allow_exec: bool,
    #[serde(default = "default_allow_apply_patch")]
    pub allow_apply_patch: bool,
    #[serde(default)]
    pub pty: PtyMode,
    #[serde(default)]
    pub default_shell: Option<String>,
    #[serde(default)]
    pub yield_time: YieldTimeConfig,
    #[serde(default)]
    pub exec_replay: ExecReplayConfig,
    #[serde(
        default = "default_exec_output",
        deserialize_with = "deserialize_exec_output"
    )]
    pub exec_output: remote_exec_host::exec::transcript_config::TranscriptConfig,
    #[serde(default = "default_request_timeout_ms")]
    pub request_timeout_ms: u64,
    #[serde(default)]
    pub liveness: remote_exec_mux::LivenessConfig,
    #[serde(default = "default_broker_disconnect_ttl_seconds")]
    pub broker_disconnect_ttl_seconds: u64,
    /// Total accepted transports, including TLS and candidate handshakes.
    #[serde(default = "default_max_connections")]
    pub max_connections: usize,
    #[serde(default)]
    pub port_forward_limits: HostPortForwardLimits,
    #[serde(default)]
    pub experimental_apply_patch_target_encoding_autodetect: bool,
    #[serde(skip, default = "ProcessEnvironment::capture_current")]
    pub process_environment: ProcessEnvironment,
    #[serde(default)]
    pub tls: Option<TlsConfig>,
    /// Accepted broker UUIDs. TLS authenticates claims; plaintext only filters them.
    /// Absent allows every broker; an explicitly empty list is a configuration error.
    #[serde(default)]
    pub allowed_brokers: Option<Vec<String>>,
    /// Expected broker UUID in listen and reverse modes. TLS authenticates it;
    /// plaintext checks only the broker claim.
    #[serde(default)]
    pub expected_broker_id: Option<String>,
    /// Maximum concurrent sessions owned by one broker.
    #[serde(default = "default_max_sessions_per_broker")]
    pub max_sessions_per_broker: usize,
    /// Maximum forward registrations owned by one broker.
    #[serde(default = "default_max_forward_streams_per_broker")]
    pub max_forward_streams_per_broker: usize,
    /// Maximum transcript bytes owned by one broker.
    #[serde(default = "default_max_transcript_bytes_per_broker")]
    pub max_transcript_bytes_per_broker: u64,
}

#[derive(Debug, Clone, Deserialize)]
pub struct ReverseConnectionConfig {
    pub broker_addr: String,
    /// Broker static target selected by reverse registration; defaults to target.
    #[serde(default)]
    pub route: Option<String>,
    #[serde(default)]
    pub alternative_addresses: Vec<String>,
    #[serde(default)]
    pub transport: DaemonTransport,
    #[serde(default)]
    pub allow_insecure_http: bool,
    #[serde(default = "default_reverse_reconnect_min_ms")]
    pub reconnect_min_ms: u64,
    #[serde(default = "default_reverse_reconnect_max_ms")]
    pub reconnect_max_ms: u64,
    #[serde(default = "default_reverse_connect_timeout_ms")]
    pub connect_timeout_ms: u64,
    #[serde(default = "default_reverse_registration_timeout_ms")]
    pub registration_timeout_ms: u64,
    #[serde(default)]
    pub tls: Option<ReverseClientTlsConfig>,
}

#[derive(Debug, Clone, Deserialize)]
pub struct ReverseClientTlsConfig {
    pub cert_pem: PathBuf,
    pub key_pem: PathBuf,
    pub ca_pem: PathBuf,
    /// Optional endpoint constraint; omission uses CA and certificate identity only.
    #[serde(default)]
    pub server_name: String,
    /// Whether server_name is used for SNI and must match the broker certificate.
    #[serde(default)]
    pub verify_server_name: bool,
    #[serde(default)]
    pub pinned_server_cert_pem: Option<PathBuf>,
}

#[derive(Debug, Clone)]
pub struct ValidatedDaemonConfig(DaemonConfig);

#[derive(Debug, Clone, Deserialize)]
pub struct TlsConfig {
    pub cert_pem: PathBuf,
    pub key_pem: PathBuf,
    pub ca_pem: PathBuf,
    #[serde(default)]
    pub pinned_client_cert_pem: Option<PathBuf>,
}

impl DaemonConfig {
    fn host_runtime_config(&self) -> HostRuntimeConfig {
        HostRuntimeConfig {
            target: self.target.clone(),
            daemon_id: self
                .daemon_id
                .as_deref()
                .unwrap_or(&self.target)
                .to_string(),
            default_workdir: self.default_workdir.clone(),
            windows_posix_root: self.windows_posix_root.clone(),
            sandbox: self.sandbox.clone(),
            enable_transfer_compression: self.enable_transfer_compression,
            transfer_limits: self.transfer_limits,
            max_open_sessions: self.max_open_sessions,
            allow_login_shell: self.allow_login_shell,
            allow_exec: self.allow_exec,
            allow_apply_patch: self.allow_apply_patch,
            pty: self.pty,
            default_shell: self.default_shell.clone(),
            yield_time: self.yield_time,
            exec_replay: self.exec_replay.clone(),
            port_forward_limits: self.port_forward_limits,
            experimental_apply_patch_target_encoding_autodetect: self
                .experimental_apply_patch_target_encoding_autodetect,
            process_environment: self.process_environment.clone(),
        }
    }

    pub(crate) fn ownership_limits(&self) -> crate::ownership::OwnershipLimits {
        crate::ownership::OwnershipLimits {
            max_sessions_per_broker: self.max_sessions_per_broker,
            max_forward_streams_per_broker: self.max_forward_streams_per_broker,
        }
    }

    pub fn state_dir(&self) -> PathBuf {
        self.state_dir
            .clone()
            .filter(|path| !path.as_os_str().is_empty())
            .unwrap_or_else(|| {
                let root = remote_exec_host::config::state_root()
                    .unwrap_or_else(|| PathBuf::from(".remote-exec-state"));
                root.join("daemon")
                    .join(self.daemon_id.as_deref().unwrap_or("uninitialized"))
            })
    }

    pub fn validate(&self) -> anyhow::Result<()> {
        self.host_runtime_config().validate()?;
        anyhow::ensure!(
            cfg!(feature = "transcript-sink") || !self.exec_output.enabled,
            "exec_output.enabled requires a daemon built with the transcript-sink feature"
        );
        self.exec_output.validate()?;
        anyhow::ensure!(
            self.exec_replay.storage != remote_exec_host::ExecReplayStorage::Memory
                || !self.exec_output.enabled,
            "exec_replay.storage = `memory` requires exec_output.enabled = false"
        );
        self.liveness.validate()?;
        anyhow::ensure!(
            self.broker_disconnect_ttl_seconds > 0
                && self
                    .broker_disconnect_ttl_seconds
                    .checked_mul(1000)
                    .is_some(),
            "broker_disconnect_ttl_seconds must be positive and fit in milliseconds"
        );
        anyhow::ensure!(
            self.request_timeout_ms > 0,
            "request_timeout_ms must be greater than zero"
        );
        anyhow::ensure!(
            self.max_connections > 0,
            "max_connections must be greater than zero"
        );
        if let Some(daemon_id) = &self.daemon_id {
            remote_exec_proto::identity::validate_canonical_uuid(daemon_id, "daemon_id")?;
        }
        anyhow::ensure!(
            self.max_sessions_per_broker > 0,
            "max_sessions_per_broker must be greater than zero"
        );
        anyhow::ensure!(
            self.max_forward_streams_per_broker > 0,
            "max_forward_streams_per_broker must be greater than zero"
        );
        anyhow::ensure!(
            self.max_transcript_bytes_per_broker > 0,
            "max_transcript_bytes_per_broker must be greater than zero"
        );
        if let Some(allowed_brokers) = &self.allowed_brokers {
            anyhow::ensure!(
                !allowed_brokers.is_empty(),
                "allowed_brokers must not be empty; omit it to allow all brokers"
            );
            for broker_id in allowed_brokers {
                remote_exec_proto::identity::validate_canonical_uuid(
                    broker_id,
                    "allowed_brokers entries",
                )?;
            }
        }
        if let Some(broker_id) = &self.expected_broker_id {
            remote_exec_proto::identity::validate_canonical_uuid(broker_id, "expected_broker_id")?;
        }
        match self.connection_mode {
            DaemonConnectionMode::Listen => anyhow::ensure!(
                self.reverse.is_none(),
                "reverse config requires connection_mode = \"reverse\""
            ),
            DaemonConnectionMode::Reverse => {
                let reverse = self
                    .reverse
                    .as_ref()
                    .context("reverse config is required when connection_mode = \"reverse\"")?;
                anyhow::ensure!(
                    reverse.reconnect_min_ms > 0
                        && reverse.reconnect_min_ms <= reverse.reconnect_max_ms,
                    "reverse reconnect bounds are invalid"
                );
                anyhow::ensure!(
                    reverse.registration_timeout_ms > 0,
                    "reverse.registration_timeout_ms must be greater than zero"
                );
                anyhow::ensure!(
                    reverse.connect_timeout_ms > 0,
                    "reverse.connect_timeout_ms must be greater than zero"
                );
                for (index, address) in reverse.alternative_addresses.iter().enumerate() {
                    anyhow::ensure!(
                        valid_reverse_address(address),
                        "reverse.alternative_addresses[{index}] must be a host:port address"
                    );
                }
                match reverse.transport {
                    DaemonTransport::Tls => anyhow::ensure!(
                        reverse.tls.is_some(),
                        "reverse.tls is required for TLS reverse transport"
                    ),
                    DaemonTransport::Http => anyhow::ensure!(
                        reverse.allow_insecure_http,
                        "reverse plain transport requires reverse.allow_insecure_http = true"
                    ),
                }
                if let Some(route) = &reverse.route {
                    anyhow::ensure!(!route.trim().is_empty(), "reverse.route must not be empty");
                }
                anyhow::ensure!(
                    reverse.transport != DaemonTransport::Http || reverse.tls.is_none(),
                    "reverse.tls requires reverse.transport = \"tls\""
                );
                if let Some(tls) = &reverse.tls {
                    anyhow::ensure!(
                        !tls.verify_server_name || !tls.server_name.is_empty(),
                        "reverse.tls.server_name is required when reverse.tls.verify_server_name = true"
                    );
                    anyhow::ensure!(
                        tls.verify_server_name || tls.server_name.is_empty(),
                        "reverse.tls.server_name requires reverse.tls.verify_server_name = true"
                    );
                }
            }
        }
        crate::tls::validate_config(self)?;
        Ok(())
    }

    pub fn request_timeout(&self) -> std::time::Duration {
        std::time::Duration::from_millis(self.request_timeout_ms)
    }

    pub fn into_validated(mut self) -> anyhow::Result<ValidatedDaemonConfig> {
        if self.daemon_id.as_deref().is_none_or(str::is_empty) {
            self.daemon_id = Some(
                crate::tls::initial_daemon_id(&self)?
                    .unwrap_or_else(|| uuid::Uuid::new_v4().to_string()),
            );
        }
        remote_exec_host::config::normalize_configured_paths(
            &mut self.default_workdir,
            &mut self.windows_posix_root,
        )?;
        self.validate()?;
        Ok(ValidatedDaemonConfig(self))
    }

    pub async fn load(path: impl AsRef<std::path::Path>) -> anyhow::Result<ValidatedDaemonConfig> {
        let path = path.as_ref().to_path_buf();
        let lock_path = path.clone();
        // Another config in this directory may hold the shared lock while
        // waiting for file I/O. Waiting here must leave the executor running.
        let _lock =
            tokio::task::spawn_blocking(move || ConfigIdentityLock::acquire(&lock_path)).await??;
        let text = tokio::fs::read_to_string(&path)
            .await
            .with_context(|| format!("reading {}", path.display()))?;
        let mut config: Self = toml::from_str(&text)?;
        if config.daemon_id.as_deref().is_none_or(str::is_empty) {
            let daemon_id = crate::tls::initial_daemon_id(&config)?
                .unwrap_or_else(|| uuid::Uuid::new_v4().to_string());
            let updated = set_top_level_string(&text, "daemon_id", &daemon_id)?;
            std::fs::write(&path, updated.as_bytes())
                .with_context(|| format!("writing generated daemon_id to {}", path.display()))?;
            config.daemon_id = Some(daemon_id);
        }
        config.into_validated()
    }
}

struct ConfigIdentityLock {
    _file: std::fs::File,
}

impl ConfigIdentityLock {
    fn acquire(config_path: &std::path::Path) -> anyhow::Result<Self> {
        use fs2::FileExt;
        let lock_path = remote_exec_host::state_lock::identity_lock_path(config_path)?;
        let file = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .open(&lock_path)
            .with_context(|| format!("opening config identity lock `{}`", lock_path.display()))?;
        file.lock_exclusive()
            .with_context(|| format!("locking config `{}`", config_path.display()))?;
        Ok(Self { _file: file })
    }
}

fn default_allow_exec() -> bool {
    true
}

fn default_allow_apply_patch() -> bool {
    true
}

fn default_daemon_listen() -> SocketAddr {
    SocketAddr::from(([127, 0, 0, 1], 0))
}

fn default_max_connections() -> usize {
    256
}

fn default_reverse_reconnect_min_ms() -> u64 {
    250
}

fn default_reverse_reconnect_max_ms() -> u64 {
    10_000
}

fn default_reverse_connect_timeout_ms() -> u64 {
    5_000
}

fn default_reverse_registration_timeout_ms() -> u64 {
    5_000
}

fn valid_reverse_address(address: &str) -> bool {
    let (host, port) = if let Some(rest) = address.strip_prefix('[') {
        let Some((host, suffix)) = rest.split_once(']') else {
            return false;
        };
        let Some(port) = suffix.strip_prefix(':') else {
            return false;
        };
        (host, port)
    } else {
        let Some((host, port)) = address.rsplit_once(':') else {
            return false;
        };
        if host.contains(':') {
            return false;
        }
        (host, port)
    };
    !host.is_empty()
        && !address.chars().any(char::is_whitespace)
        && port.parse::<u16>().is_ok_and(|port| port > 0)
}

impl ValidatedDaemonConfig {
    pub fn into_inner(self) -> DaemonConfig {
        self.0
    }
}

impl AsRef<DaemonConfig> for ValidatedDaemonConfig {
    fn as_ref(&self) -> &DaemonConfig {
        &self.0
    }
}

impl Deref for ValidatedDaemonConfig {
    type Target = DaemonConfig;

    fn deref(&self) -> &Self::Target {
        &self.0
    }
}

impl From<DaemonConfig> for HostRuntimeConfig {
    fn from(value: DaemonConfig) -> Self {
        Self::from(&value)
    }
}

impl From<&DaemonConfig> for HostRuntimeConfig {
    fn from(value: &DaemonConfig) -> Self {
        value.host_runtime_config()
    }
}

fn default_allow_login_shell() -> bool {
    true
}

fn default_enable_transfer_compression() -> bool {
    true
}

fn default_max_open_sessions() -> usize {
    remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS
}

fn default_max_sessions_per_broker() -> usize {
    remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS
}

const fn default_broker_disconnect_ttl_seconds() -> u64 {
    3600
}

fn default_max_forward_streams_per_broker() -> usize {
    256
}

fn deserialize_exec_output<'de, D>(
    deserializer: D,
) -> Result<remote_exec_host::exec::transcript_config::TranscriptConfig, D::Error>
where
    D: serde::Deserializer<'de>,
{
    #[derive(serde::Deserialize)]
    struct Options {
        enabled: Option<bool>,
        #[serde(flatten)]
        config: remote_exec_host::exec::transcript_config::TranscriptConfig,
    }
    let mut options = <Options as serde::Deserialize>::deserialize(deserializer)?;
    options.config.enabled = options.enabled.unwrap_or(cfg!(feature = "transcript-sink"));
    Ok(options.config)
}

fn default_exec_output() -> remote_exec_host::exec::transcript_config::TranscriptConfig {
    remote_exec_host::exec::transcript_config::TranscriptConfig {
        enabled: cfg!(feature = "transcript-sink"),
        ..Default::default()
    }
}

fn default_max_transcript_bytes_per_broker() -> u64 {
    1024 * 1024 * 1024
}

pub const DEFAULT_REQUEST_TIMEOUT_MS: u64 = 300_000;

fn default_request_timeout_ms() -> u64 {
    DEFAULT_REQUEST_TIMEOUT_MS
}
