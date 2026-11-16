use std::net::SocketAddr;
use std::ops::Deref;
use std::path::PathBuf;

use anyhow::Context;
use remote_exec_host::HostRuntimeConfig;
use remote_exec_host::config::HostRuntimeConfigSource;
use remote_exec_proto::sandbox::FilesystemSandbox;
use remote_exec_proto::transfer::TransferLimits;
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
    /// Stable daemon identity advertised in `Welcome`. Empty means generate and
    /// persist during identity initialization.
    #[serde(default)]
    pub daemon_id: Option<String>,
    /// Dedicated daemon state directory. Defaults to a path derived from
    /// `daemon_id`.
    #[serde(default)]
    pub state_dir: Option<PathBuf>,
    /// Source config path when loaded from disk. Used only to write a generated
    /// `daemon_id` back into the config.
    #[serde(skip)]
    pub source_path: Option<PathBuf>,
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
    #[serde(default)]
    pub exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig,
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
    /// Authenticated broker principals allowed to connect over TLS. Absent
    /// allows any broker (legacy/self-asserted); an explicitly empty list is a
    /// configuration error.
    #[serde(default)]
    pub allowed_brokers: Option<Vec<String>>,
    /// Broker principal expected for reverse connections.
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
    pub server_name: String,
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

impl From<HostRuntimeConfig> for DaemonConfig {
    fn from(value: HostRuntimeConfig) -> Self {
        let HostRuntimeConfig {
            target,
            daemon_id,
            default_workdir,
            windows_posix_root,
            sandbox,
            enable_transfer_compression,
            transfer_limits,
            max_open_sessions,
            allow_login_shell,
            allow_exec,
            allow_apply_patch,
            pty,
            default_shell,
            yield_time,
            exec_replay,
            port_forward_limits,
            experimental_apply_patch_target_encoding_autodetect,
            process_environment,
        } = value;
        Self {
            target,
            listen: SocketAddr::from(([127, 0, 0, 1], 0)),
            daemon_id: Some(daemon_id),
            state_dir: None,
            source_path: None,
            connection_mode: DaemonConnectionMode::Listen,
            reverse: None,
            default_workdir,
            windows_posix_root,
            transport: DaemonTransport::Http,
            sandbox,
            enable_transfer_compression,
            transfer_limits,
            max_open_sessions,
            allow_login_shell,
            allow_exec,
            allow_apply_patch,
            pty,
            default_shell,
            yield_time,
            exec_replay,
            exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig::default(),
            request_timeout_ms: DEFAULT_REQUEST_TIMEOUT_MS,
            liveness: Default::default(),
            broker_disconnect_ttl_seconds: default_broker_disconnect_ttl_seconds(),
            max_connections: default_max_connections(),
            port_forward_limits,
            experimental_apply_patch_target_encoding_autodetect,
            process_environment,
            tls: None,
            allowed_brokers: None,
            expected_broker_id: None,
            max_sessions_per_broker: default_max_sessions_per_broker(),
            max_forward_streams_per_broker: default_max_forward_streams_per_broker(),
            max_transcript_bytes_per_broker: default_max_transcript_bytes_per_broker(),
        }
    }
}

impl DaemonConfig {
    fn host_runtime_config_source(&self) -> HostRuntimeConfigSource<'_> {
        HostRuntimeConfigSource {
            target: &self.target,
            daemon_id: self.daemon_id.as_deref().unwrap_or(&self.target),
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

    pub(crate) fn ownership_limits(&self) -> crate::ownership::OwnershipLimits {
        crate::ownership::OwnershipLimits {
            max_sessions_per_broker: self.max_sessions_per_broker,
            max_forward_streams_per_broker: self.max_forward_streams_per_broker,
            max_transcript_bytes_per_broker: self.max_transcript_bytes_per_broker,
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

    pub fn normalize_paths(&mut self) {
        let mut host_config = HostRuntimeConfig::from_source(self.host_runtime_config_source());
        host_config.normalize_paths();
        self.default_workdir = host_config.default_workdir;
    }

    pub fn validate(&self) -> anyhow::Result<()> {
        HostRuntimeConfig::from(self)
            .into_normalized_validated()
            .map(|_| ())?;
        self.exec_output.validate()?;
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
            anyhow::ensure!(!daemon_id.is_empty(), "daemon_id must not be empty");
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
                uuid::Uuid::parse_str(broker_id)
                    .map_err(|_| anyhow::anyhow!("allowed_brokers entries must be UUIDs"))?;
            }
        }
        if let Some(broker_id) = &self.expected_broker_id {
            anyhow::ensure!(
                !broker_id.is_empty(),
                "expected_broker_id must not be empty"
            );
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
                if reverse
                    .tls
                    .as_ref()
                    .is_some_and(|tls| tls.pinned_server_cert_pem.is_some())
                {
                    anyhow::bail!(
                        "reverse.tls.pinned_server_cert_pem is not supported; use CA and server_name verification"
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
            self.daemon_id = Some(uuid::Uuid::new_v4().to_string());
        }
        self.normalize_paths();
        self.validate()?;
        Ok(ValidatedDaemonConfig(self))
    }

    pub async fn load(path: impl AsRef<std::path::Path>) -> anyhow::Result<ValidatedDaemonConfig> {
        let path = path.as_ref().to_path_buf();
        let _lock = ConfigIdentityLock::acquire(&path)?;
        let text = tokio::fs::read_to_string(&path)
            .await
            .with_context(|| format!("reading {}", path.display()))?;
        let mut config: Self = toml::from_str(&text)?;
        config.source_path = Some(path.clone());
        if config.daemon_id.as_deref().is_none_or(str::is_empty) {
            let daemon_id = uuid::Uuid::new_v4().to_string();
            let updated = set_top_level_string(&text, "daemon_id", &daemon_id)?;
            std::fs::write(&path, updated.as_bytes())
                .with_context(|| format!("writing generated daemon_id to {}", path.display()))?;
            config.daemon_id = Some(daemon_id);
        }
        config.into_validated()
    }

    pub fn source_path(&self) -> Option<&std::path::Path> {
        self.source_path.as_deref()
    }
}

fn set_top_level_string(text: &str, key: &str, value: &str) -> anyhow::Result<String> {
    let mut document: toml_edit::DocumentMut = text
        .parse()
        .map_err(|error| anyhow::anyhow!("parsing config: {error}"))?;
    let decor = document
        .get(key)
        .and_then(|item| item.as_value())
        .map(|value| value.decor().clone());
    let mut generated = toml_edit::Value::from(value);
    if let Some(decor) = decor {
        *generated.decor_mut() = decor;
    }
    document[key] = toml_edit::Item::Value(generated);
    Ok(document.to_string())
}

struct ConfigIdentityLock {
    _file: std::fs::File,
}

impl ConfigIdentityLock {
    fn acquire(config_path: &std::path::Path) -> anyhow::Result<Self> {
        use fs2::FileExt;
        let file_name = config_path
            .file_name()
            .and_then(|name| name.to_str())
            .unwrap_or("daemon.toml");
        let lock_path = config_path.with_file_name(format!(".{file_name}.identity.lock"));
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
        Self::from_source(value.host_runtime_config_source())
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

fn default_max_transcript_bytes_per_broker() -> u64 {
    1024 * 1024 * 1024
}

pub const DEFAULT_REQUEST_TIMEOUT_MS: u64 = 300_000;

fn default_request_timeout_ms() -> u64 {
    DEFAULT_REQUEST_TIMEOUT_MS
}
