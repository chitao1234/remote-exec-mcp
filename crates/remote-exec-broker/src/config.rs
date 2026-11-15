use std::collections::BTreeMap;
use std::net::SocketAddr;
use std::ops::Deref;
use std::path::{Path, PathBuf};
use std::time::Duration;

use anyhow::Context;
use remote_exec_host::config::{
    DEFAULT_MAX_OPEN_SESSIONS, HostRuntimeConfigSource, HostRuntimeConfigValidation,
};
use remote_exec_host::{
    HostPortForwardLimits, HostRuntimeConfig, ProcessEnvironment, PtyMode, YieldTimeConfig,
};
use remote_exec_proto::sandbox::FilesystemSandbox;
use remote_exec_proto::transfer::TransferLimits;
use serde::Deserialize;

use crate::local;
use crate::port_forward::BrokerPortForwardLimits;

pub(crate) const DEFAULT_MAX_EXEC_SESSIONS: usize = 1_000_000;

#[derive(Debug, Clone, Deserialize)]
pub struct BrokerConfig {
    /// Explicit stable broker principal. Empty means generate/persist during
    /// identity initialization.
    #[serde(default = "default_broker_id")]
    pub broker_id: String,
    /// Dedicated broker state directory for durable mappings. Defaults to a
    /// path derived from `broker_id`.
    #[serde(default)]
    pub state_dir: Option<PathBuf>,
    /// Source config path when loaded from disk. Used only to write a generated
    /// `broker_id` back into the config.
    #[serde(skip)]
    pub source_path: Option<PathBuf>,
    #[serde(default)]
    pub mcp: McpServerConfig,
    #[serde(default)]
    pub targets: BTreeMap<String, TargetConfig>,
    /// Selects either the broker host (`[local]`) or an existing remote target
    /// (`local = "target-name"`) as the public `local` endpoint.
    #[serde(default)]
    pub local: Option<LocalConfig>,
    #[serde(default)]
    pub host_sandbox: Option<FilesystemSandbox>,
    #[serde(default = "default_enable_transfer_compression")]
    pub enable_transfer_compression: bool,
    #[serde(default)]
    pub exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig,
    #[serde(default)]
    pub disable_structured_content: bool,
    #[serde(default = "default_prepend_tool_names")]
    pub prepend_tool_names: bool,
    #[serde(default)]
    pub tools: BrokerToolsConfig,
    #[serde(default)]
    pub port_forward_limits: BrokerPortForwardLimits,
    #[serde(default = "default_max_exec_sessions")]
    pub max_exec_sessions: usize,
    #[serde(default = "default_connection_rotate_after_ms")]
    pub connection_rotate_after_ms: u64,
    #[serde(default)]
    pub health_refresh: BrokerHealthRefreshConfig,
    #[serde(default)]
    pub liveness: LivenessConfig,
    #[serde(default)]
    pub reverse: Option<ReverseListenerConfig>,
}

#[derive(Debug, Clone, Copy, Default, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "lowercase")]
pub enum ReverseTransport {
    #[default]
    Tls,
    Http,
}

#[derive(Debug, Clone, Deserialize)]
pub struct ReverseListenerConfig {
    pub listen: SocketAddr,
    #[serde(default)]
    pub transport: ReverseTransport,
    #[serde(default)]
    pub allow_insecure_http: bool,
    #[serde(default)]
    pub tls: Option<ReverseListenerTlsConfig>,
    #[serde(default = "default_reverse_registration_timeout_ms")]
    pub registration_timeout_ms: u64,
    #[serde(default = "default_reverse_lane_wait_timeout_ms")]
    pub lane_wait_timeout_ms: u64,
    #[serde(default = "default_reverse_max_connections")]
    pub max_connections: usize,
}

#[derive(Debug, Clone, Deserialize)]
pub struct ReverseListenerTlsConfig {
    pub cert_pem: PathBuf,
    pub key_pem: PathBuf,
    pub ca_pem: PathBuf,
}

#[derive(Debug, Clone)]
pub struct ValidatedBrokerConfig(BrokerConfig);

#[derive(Debug, Clone, Copy, Default, Deserialize, PartialEq, Eq)]
pub struct BrokerToolsConfig {
    #[serde(default)]
    pub file: FileToolConfig,
}

const fn default_prepend_tool_names() -> bool {
    true
}

fn default_max_exec_sessions() -> usize {
    DEFAULT_MAX_EXEC_SESSIONS
}

fn default_broker_id() -> String {
    String::new()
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
    fn acquire(config_path: &Path) -> anyhow::Result<Self> {
        use fs2::FileExt;
        let file_name = config_path
            .file_name()
            .and_then(|name| name.to_str())
            .unwrap_or("broker.toml");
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

const fn default_connection_rotate_after_ms() -> u64 {
    600_000
}

const DEFAULT_TARGET_HEALTHY_REFRESH_INTERVAL_MS: u64 = 60_000;
const DEFAULT_TARGET_UNHEALTHY_REFRESH_INTERVAL_MS: u64 = 15_000;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BrokerHealthRefreshConfig {
    pub healthy_interval_ms: u64,
    pub unhealthy_interval_ms: u64,
}

impl Default for BrokerHealthRefreshConfig {
    fn default() -> Self {
        Self {
            healthy_interval_ms: default_target_healthy_health_refresh_interval_ms(),
            unhealthy_interval_ms: default_target_unhealthy_health_refresh_interval_ms(),
        }
    }
}

impl<'de> Deserialize<'de> for BrokerHealthRefreshConfig {
    fn deserialize<D>(deserializer: D) -> Result<Self, D::Error>
    where
        D: serde::Deserializer<'de>,
    {
        #[derive(Deserialize)]
        struct RawBrokerHealthRefreshConfig {
            #[serde(default)]
            healthy_interval_ms: Option<u64>,
            #[serde(default)]
            unhealthy_interval_ms: Option<u64>,
            #[serde(default)]
            interval_ms: Option<u64>,
        }

        let raw = RawBrokerHealthRefreshConfig::deserialize(deserializer)?;
        Ok(Self {
            healthy_interval_ms: raw
                .healthy_interval_ms
                .or(raw.interval_ms)
                .unwrap_or_else(default_target_healthy_health_refresh_interval_ms),
            unhealthy_interval_ms: raw
                .unhealthy_interval_ms
                .or(raw.interval_ms)
                .unwrap_or_else(default_target_unhealthy_health_refresh_interval_ms),
        })
    }
}

#[derive(Debug, Clone, Copy, Deserialize, PartialEq, Eq)]
pub struct LivenessConfig {
    #[serde(default = "default_liveness_interval_ms")]
    pub interval_ms: u64,
    #[serde(default = "default_liveness_timeout_ms")]
    pub timeout_ms: u64,
    #[serde(default = "default_liveness_missed_pongs")]
    pub missed_pongs: u32,
}

impl Default for LivenessConfig {
    fn default() -> Self {
        Self {
            interval_ms: default_liveness_interval_ms(),
            timeout_ms: default_liveness_timeout_ms(),
            missed_pongs: default_liveness_missed_pongs(),
        }
    }
}

impl LivenessConfig {
    pub(crate) fn validate(self) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.interval_ms > 0,
            "liveness.interval_ms must be greater than zero"
        );
        anyhow::ensure!(
            self.timeout_ms > 0,
            "liveness.timeout_ms must be greater than zero"
        );
        anyhow::ensure!(
            self.missed_pongs > 0,
            "liveness.missed_pongs must be greater than zero"
        );
        Ok(())
    }

    pub(crate) fn interval(self) -> Duration {
        Duration::from_millis(self.interval_ms)
    }

    pub(crate) fn timeout(self) -> Duration {
        Duration::from_millis(self.timeout_ms)
    }

    pub(crate) fn max_silence(self) -> Duration {
        Duration::from_millis(
            self.interval_ms
                .saturating_mul(u64::from(self.missed_pongs) + 1)
                .saturating_add(self.timeout_ms),
        )
    }
}

const fn default_liveness_interval_ms() -> u64 {
    10_000
}

const fn default_liveness_timeout_ms() -> u64 {
    10_000
}

const fn default_liveness_missed_pongs() -> u32 {
    3
}

#[derive(Debug, Clone, Copy, Deserialize, PartialEq, Eq)]
pub struct FileToolConfig {
    #[serde(default)]
    pub read: bool,
    #[serde(default)]
    pub write: bool,
    #[serde(default)]
    pub edit: bool,
    #[serde(default = "default_file_tool_read_limit_lines")]
    pub default_read_limit_lines: u64,
    #[serde(default = "default_file_tool_max_read_limit_lines")]
    pub max_read_limit_lines: u64,
    #[serde(default = "default_file_tool_max_read_bytes")]
    pub max_read_bytes: u64,
}

impl Default for FileToolConfig {
    fn default() -> Self {
        Self {
            read: false,
            write: false,
            edit: false,
            default_read_limit_lines: default_file_tool_read_limit_lines(),
            max_read_limit_lines: default_file_tool_max_read_limit_lines(),
            max_read_bytes: default_file_tool_max_read_bytes(),
        }
    }
}

impl FileToolConfig {
    pub(crate) fn validate(&self) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.default_read_limit_lines > 0,
            "tools.file.default_read_limit_lines must be greater than zero"
        );
        anyhow::ensure!(
            self.max_read_limit_lines > 0,
            "tools.file.max_read_limit_lines must be greater than zero"
        );
        anyhow::ensure!(
            self.default_read_limit_lines <= self.max_read_limit_lines,
            "tools.file.default_read_limit_lines must be less than or equal to tools.file.max_read_limit_lines"
        );
        anyhow::ensure!(
            self.max_read_bytes > 0,
            "tools.file.max_read_bytes must be greater than zero"
        );
        Ok(())
    }
}

impl BrokerToolsConfig {
    pub(crate) fn validate(&self) -> anyhow::Result<()> {
        self.file.validate()
    }
}

impl BrokerHealthRefreshConfig {
    pub(crate) fn validate(&self) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.healthy_interval_ms > 0,
            "health_refresh.healthy_interval_ms must be greater than zero"
        );
        anyhow::ensure!(
            self.unhealthy_interval_ms > 0,
            "health_refresh.unhealthy_interval_ms must be greater than zero"
        );
        Ok(())
    }

    pub(crate) fn healthy_interval(self) -> Duration {
        Duration::from_millis(self.healthy_interval_ms)
    }

    pub(crate) fn unhealthy_interval(self) -> Duration {
        Duration::from_millis(self.unhealthy_interval_ms)
    }
}

#[derive(Debug, Clone, Deserialize, Default)]
#[serde(tag = "transport", rename_all = "snake_case")]
pub enum McpServerConfig {
    #[default]
    Stdio,
    StreamableHttp {
        listen: SocketAddr,
        #[serde(default = "default_streamable_http_path")]
        path: String,
        #[serde(default = "default_streamable_http_stateful")]
        stateful: bool,
        #[serde(
            default = "default_streamable_http_sse_keep_alive",
            rename = "sse_keep_alive_ms",
            deserialize_with = "deserialize_sse_interval"
        )]
        sse_keep_alive: SseInterval,
        #[serde(
            default = "default_streamable_http_sse_retry",
            rename = "sse_retry_ms",
            deserialize_with = "deserialize_sse_interval"
        )]
        sse_retry: SseInterval,
    },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SseInterval {
    Disabled,
    Duration(std::time::Duration),
}

impl SseInterval {
    pub(crate) fn as_duration(self) -> Option<std::time::Duration> {
        match self {
            Self::Disabled => None,
            Self::Duration(duration) => Some(duration),
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
pub struct TargetConfig {
    pub base_url: String,
    #[serde(default)]
    pub alternative_addresses: Vec<String>,
    #[serde(default)]
    pub timeouts: TargetTimeoutConfig,
    #[serde(default)]
    pub ca_pem: Option<PathBuf>,
    #[serde(default)]
    pub client_cert_pem: Option<PathBuf>,
    #[serde(default)]
    pub client_key_pem: Option<PathBuf>,
    #[serde(default)]
    pub allow_insecure_http: bool,
    #[serde(default)]
    pub skip_server_name_verification: bool,
    #[serde(default)]
    pub pinned_server_cert_pem: Option<PathBuf>,
    pub expected_daemon_name: Option<String>,
    /// Stable daemon principal expected for this target.
    #[serde(default)]
    pub expected_daemon_id: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum TargetTransportKind {
    Http,
    Https,
}

const DEFAULT_TARGET_CONNECT_TIMEOUT_MS: u64 = 5_000;
const DEFAULT_TARGET_TRANSPORT_IDLE_TIMEOUT_MS: u64 = 120_000;
const DEFAULT_TARGET_REQUEST_TIMEOUT_MS: u64 = 310_000;
const DEFAULT_TARGET_STARTUP_PROBE_TIMEOUT_MS: u64 = 10_000;

#[derive(Debug, Clone, Copy, Deserialize, PartialEq, Eq)]
pub struct TargetTimeoutConfig {
    #[serde(default = "default_target_connect_timeout_ms")]
    pub connect_ms: u64,
    #[serde(default = "default_target_transport_idle_timeout_ms")]
    pub transport_idle_ms: u64,
    #[serde(default = "default_target_request_timeout_ms")]
    pub request_ms: u64,
    #[serde(default = "default_target_startup_probe_timeout_ms")]
    pub startup_probe_ms: u64,
}

impl Default for TargetTimeoutConfig {
    fn default() -> Self {
        Self {
            connect_ms: DEFAULT_TARGET_CONNECT_TIMEOUT_MS,
            transport_idle_ms: DEFAULT_TARGET_TRANSPORT_IDLE_TIMEOUT_MS,
            request_ms: DEFAULT_TARGET_REQUEST_TIMEOUT_MS,
            startup_probe_ms: DEFAULT_TARGET_STARTUP_PROBE_TIMEOUT_MS,
        }
    }
}

impl TargetTimeoutConfig {
    pub(crate) fn validate(&self, target_name: &str) -> anyhow::Result<()> {
        validate_timeout_ms(target_name, "connect_ms", self.connect_ms)?;
        validate_timeout_ms(target_name, "request_ms", self.request_ms)?;
        validate_timeout_ms(target_name, "startup_probe_ms", self.startup_probe_ms)?;
        Ok(())
    }

    pub(crate) fn connect_timeout(self) -> Duration {
        Duration::from_millis(self.connect_ms)
    }

    pub(crate) fn request_timeout(self) -> Duration {
        Duration::from_millis(self.request_ms)
    }

    pub(crate) fn startup_probe_timeout(self) -> Duration {
        Duration::from_millis(self.startup_probe_ms)
    }

    pub(crate) fn transport_idle_timeout(self) -> Option<Duration> {
        (self.transport_idle_ms > 0).then(|| Duration::from_millis(self.transport_idle_ms))
    }
}

#[derive(Debug, Clone, Deserialize)]
#[serde(untagged)]
pub enum LocalConfig {
    Remote(String),
    Embedded(Box<LocalTargetConfig>),
}

impl LocalConfig {
    pub(crate) fn embedded(&self) -> Option<&LocalTargetConfig> {
        match self {
            Self::Embedded(config) => Some(config.as_ref()),
            Self::Remote(_) => None,
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
pub struct LocalTargetConfig {
    pub default_workdir: PathBuf,
    #[serde(default)]
    pub windows_posix_root: Option<PathBuf>,
    #[serde(default = "default_allow_login_shell")]
    pub allow_login_shell: bool,
    #[serde(default)]
    pub pty: PtyMode,
    #[serde(default)]
    pub default_shell: Option<String>,
    #[serde(default)]
    pub yield_time: YieldTimeConfig,
    #[serde(default)]
    pub exec_replay: remote_exec_host::ExecReplayConfig,
    #[serde(default)]
    pub transfer_limits: TransferLimits,
    #[serde(default)]
    pub port_forward_limits: HostPortForwardLimits,
    #[serde(default)]
    pub experimental_apply_patch_target_encoding_autodetect: bool,
}

impl TargetConfig {
    pub(crate) fn is_reverse(&self) -> bool {
        self.base_url == "reverse://"
    }

    pub(crate) fn validate(&self, name: &str) -> anyhow::Result<()> {
        self.timeouts.validate(name)?;

        if self.is_reverse() {
            anyhow::ensure!(
                self.alternative_addresses.is_empty(),
                "target `{name}` uses reverse mode; configure alternative_addresses in the daemon reverse settings"
            );
            anyhow::ensure!(
                !self.skip_server_name_verification,
                "target `{name}` cannot set skip_server_name_verification in reverse mode"
            );
            anyhow::ensure!(
                self.pinned_server_cert_pem.is_none(),
                "target `{name}` cannot set pinned_server_cert_pem in reverse mode; reverse TLS identity is bound by the client certificate common name"
            );
            return Ok(());
        }

        if self.base_url.starts_with("http://") {
            self.validate_http_transport(name)?;
        } else {
            self.validate_https_transport(name)?;
        }

        let base = reqwest::Url::parse(&self.base_url)
            .map_err(|error| anyhow::anyhow!("target `{name}` has invalid base_url: {error}"))?;
        for (index, address) in self.alternative_addresses.iter().enumerate() {
            let candidate = reqwest::Url::parse(address).map_err(|error| {
                anyhow::anyhow!(
                    "target `{name}` alternative_addresses[{index}] is invalid: {error}"
                )
            })?;
            anyhow::ensure!(
                candidate.scheme() == base.scheme(),
                "target `{name}` alternative_addresses[{index}] must use the same transport as base_url"
            );
            anyhow::ensure!(
                candidate.host_str().is_some() && candidate.port_or_known_default().is_some(),
                "target `{name}` alternative_addresses[{index}] must include a host and port"
            );
            anyhow::ensure!(
                candidate.username().is_empty()
                    && candidate.password().is_none()
                    && candidate.path() == "/"
                    && candidate.query().is_none()
                    && candidate.fragment().is_none(),
                "target `{name}` alternative_addresses[{index}] must contain only scheme, host, and port"
            );
        }
        Ok(())
    }

    pub(crate) fn transport_kind(&self) -> TargetTransportKind {
        if self.base_url.starts_with("http://") {
            TargetTransportKind::Http
        } else {
            TargetTransportKind::Https
        }
    }

    fn validate_http_transport(&self, name: &str) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.allow_insecure_http,
            "target `{name}` uses http://; http:// targets require allow_insecure_http = true"
        );
        anyhow::ensure!(
            !self.skip_server_name_verification,
            "target `{name}` cannot set skip_server_name_verification for http:// targets"
        );
        anyhow::ensure!(
            self.pinned_server_cert_pem.is_none(),
            "target `{name}` cannot set pinned_server_cert_pem for http:// targets"
        );
        Ok(())
    }

    fn validate_https_transport(&self, name: &str) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.base_url.starts_with("https://"),
            "target `{name}` base_url must start with http:// or https://"
        );
        anyhow::ensure!(self.ca_pem.is_some(), "target `{name}` is missing ca_pem");
        anyhow::ensure!(
            self.client_cert_pem.is_some(),
            "target `{name}` is missing client_cert_pem"
        );
        anyhow::ensure!(
            self.client_key_pem.is_some(),
            "target `{name}` is missing client_key_pem"
        );
        Ok(())
    }
}

impl LocalTargetConfig {
    fn host_runtime_config_source<'a>(
        &'a self,
        broker_id: &'a str,
        sandbox: Option<&'a FilesystemSandbox>,
        enable_transfer_compression: bool,
        process_environment: &'a ProcessEnvironment,
    ) -> HostRuntimeConfigSource<'a> {
        HostRuntimeConfigSource {
            target: local::TARGET_NAME,
            daemon_id: broker_id,
            default_workdir: &self.default_workdir,
            windows_posix_root: self.windows_posix_root.as_deref(),
            sandbox,
            enable_transfer_compression,
            transfer_limits: self.transfer_limits,
            max_open_sessions: DEFAULT_MAX_OPEN_SESSIONS,
            allow_login_shell: self.allow_login_shell,
            allow_exec: true,
            allow_apply_patch: true,
            pty: self.pty,
            default_shell: self.default_shell.as_deref(),
            yield_time: self.yield_time,
            exec_replay: &self.exec_replay,
            port_forward_limits: self.port_forward_limits,
            experimental_apply_patch_target_encoding_autodetect: self
                .experimental_apply_patch_target_encoding_autodetect,
            process_environment,
        }
    }

    pub fn host_runtime_config(
        &self,
        broker_id: &str,
        sandbox: Option<FilesystemSandbox>,
        enable_transfer_compression: bool,
    ) -> HostRuntimeConfig {
        let process_environment = ProcessEnvironment::capture_current();
        HostRuntimeConfig::from_source(self.host_runtime_config_source(
            broker_id,
            sandbox.as_ref(),
            enable_transfer_compression,
            &process_environment,
        ))
    }

    fn validate_host_runtime_config(
        &self,
        broker_id: &str,
        sandbox: Option<&FilesystemSandbox>,
        enable_transfer_compression: bool,
    ) -> anyhow::Result<HostRuntimeConfig> {
        let process_environment = ProcessEnvironment::capture_current();
        self.host_runtime_config_source(
            broker_id,
            sandbox,
            enable_transfer_compression,
            &process_environment,
        )
        .into_normalized_validated_config(HostRuntimeConfigValidation::new("local.default_workdir"))
    }
}

impl McpServerConfig {
    pub fn validate(&self) -> anyhow::Result<()> {
        match self {
            Self::Stdio => Ok(()),
            Self::StreamableHttp { path, .. } => {
                anyhow::ensure!(
                    path.starts_with('/'),
                    "streamable_http MCP path must start with `/`"
                );
                Ok(())
            }
        }
    }
}

impl BrokerConfig {
    pub fn state_dir(&self) -> PathBuf {
        self.state_dir
            .clone()
            .filter(|path| !path.as_os_str().is_empty())
            .unwrap_or_else(|| {
                let root = remote_exec_host::config::state_root()
                    .unwrap_or_else(|| PathBuf::from(".remote-exec-state"));
                root.join("broker").join(&self.broker_id)
            })
    }

    pub(crate) fn normalize_paths(&mut self) {
        if let Some(LocalConfig::Embedded(local)) = &mut self.local {
            let process_environment = ProcessEnvironment::capture_current();
            let mut host_config = HostRuntimeConfig::from_source(local.host_runtime_config_source(
                &self.broker_id,
                None,
                self.enable_transfer_compression,
                &process_environment,
            ));
            host_config.normalize_paths();
            local.default_workdir = host_config.default_workdir;
        }
    }

    pub(crate) fn validate(&self) -> anyhow::Result<()> {
        if !self.broker_id.is_empty() {
            uuid::Uuid::parse_str(&self.broker_id)
                .map_err(|_| anyhow::anyhow!("broker_id must be a UUID"))?;
        }
        self.mcp.validate()?;
        self.exec_output.validate()?;
        self.port_forward_limits.validate()?;
        anyhow::ensure!(
            self.max_exec_sessions > 0,
            "max_exec_sessions must be greater than zero"
        );
        if let Some(LocalConfig::Embedded(local)) = &self.local {
            local.transfer_limits.validate()?;
        }
        self.tools.validate()?;
        self.health_refresh.validate()?;
        self.liveness.validate()?;
        let mut seen_daemon_ids = std::collections::BTreeMap::new();
        for (name, target) in &self.targets {
            if let Some(daemon_id) = &target.expected_daemon_id {
                if let Some(previous) = seen_daemon_ids.insert(daemon_id.clone(), name) {
                    anyhow::bail!(
                        "targets `{previous}` and `{name}` both expect daemon `{daemon_id}`; they would share one daemon link"
                    );
                }
            }
            if target.timeouts.transport_idle_ms > 0 {
                anyhow::ensure!(
                    target.timeouts.transport_idle_ms
                        > self.liveness.max_silence().as_millis() as u64,
                    "target `{name}` transport_idle_ms must exceed the liveness silence window"
                );
            }
        }
        if let Some(reverse) = &self.reverse {
            anyhow::ensure!(
                reverse.registration_timeout_ms > 0,
                "reverse.registration_timeout_ms must be greater than zero"
            );
            anyhow::ensure!(
                reverse.lane_wait_timeout_ms > 0,
                "reverse.lane_wait_timeout_ms must be greater than zero"
            );
            anyhow::ensure!(
                reverse.max_connections > 0,
                "reverse.max_connections must be greater than zero"
            );
            match reverse.transport {
                ReverseTransport::Tls => anyhow::ensure!(
                    reverse.tls.is_some(),
                    "reverse.tls is required when reverse.transport = \"tls\""
                ),
                ReverseTransport::Http => {
                    anyhow::ensure!(
                        reverse.allow_insecure_http,
                        "reverse plain HTTP requires reverse.allow_insecure_http = true"
                    );
                    anyhow::ensure!(
                        reverse.tls.is_none(),
                        "reverse.tls cannot be set when reverse.transport = \"http\""
                    );
                }
            }
        }
        anyhow::ensure!(
            !self.targets.contains_key(local::TARGET_NAME),
            "configured target name `{}` is reserved for broker-host filesystem access",
            local::TARGET_NAME
        );
        if let Some(local) = &self.local {
            match local {
                LocalConfig::Embedded(local) => {
                    local
                        .validate_host_runtime_config(
                            &self.broker_id,
                            self.host_sandbox.as_ref(),
                            self.enable_transfer_compression,
                        )
                        .map(|_| ())?;
                }
                LocalConfig::Remote(target) => {
                    anyhow::ensure!(!target.is_empty(), "local relay target must not be empty");
                    anyhow::ensure!(
                        target != local::TARGET_NAME,
                        "local relay target cannot be `local`"
                    );
                    anyhow::ensure!(
                        self.targets.contains_key(target),
                        "local relay target `{target}` is not configured"
                    );
                }
            }
        }
        for (name, target) in &self.targets {
            target.validate(name)?;
            if target.is_reverse() {
                anyhow::ensure!(
                    self.reverse.is_some(),
                    "target `{name}` uses reverse mode but broker reverse listener is not configured"
                );
            }
        }
        Ok(())
    }

    pub fn into_validated(mut self) -> anyhow::Result<ValidatedBrokerConfig> {
        if self.broker_id.is_empty() {
            self.broker_id = uuid::Uuid::new_v4().to_string();
        }
        self.normalize_paths();
        self.validate()?;
        Ok(ValidatedBrokerConfig(self))
    }

    pub async fn load(path: impl AsRef<std::path::Path>) -> anyhow::Result<ValidatedBrokerConfig> {
        let path = path.as_ref().to_path_buf();
        let _lock = ConfigIdentityLock::acquire(&path)?;
        let text = tokio::fs::read_to_string(&path)
            .await
            .with_context(|| format!("reading {}", path.display()))?;
        let mut config: Self = toml::from_str(&text)?;
        config.source_path = Some(path.clone());
        if config.broker_id.is_empty() {
            let broker_id = uuid::Uuid::new_v4().to_string();
            let updated = set_top_level_string(&text, "broker_id", &broker_id)?;
            std::fs::write(&path, updated.as_bytes())
                .with_context(|| format!("writing generated broker_id to {}", path.display()))?;
            config.broker_id = broker_id;
        }
        config.into_validated()
    }
}

impl ValidatedBrokerConfig {
    pub fn into_inner(self) -> BrokerConfig {
        self.0
    }
}

impl AsRef<BrokerConfig> for ValidatedBrokerConfig {
    fn as_ref(&self) -> &BrokerConfig {
        &self.0
    }
}

impl Deref for ValidatedBrokerConfig {
    type Target = BrokerConfig;

    fn deref(&self) -> &Self::Target {
        &self.0
    }
}

fn default_allow_login_shell() -> bool {
    true
}

fn default_enable_transfer_compression() -> bool {
    true
}

fn default_reverse_registration_timeout_ms() -> u64 {
    5_000
}

fn default_reverse_lane_wait_timeout_ms() -> u64 {
    30_000
}

fn default_reverse_max_connections() -> usize {
    1024
}

fn default_file_tool_read_limit_lines() -> u64 {
    2_000
}

fn default_file_tool_max_read_limit_lines() -> u64 {
    20_000
}

fn default_file_tool_max_read_bytes() -> u64 {
    4 * 1024 * 1024
}

fn default_target_connect_timeout_ms() -> u64 {
    DEFAULT_TARGET_CONNECT_TIMEOUT_MS
}

fn default_target_transport_idle_timeout_ms() -> u64 {
    DEFAULT_TARGET_TRANSPORT_IDLE_TIMEOUT_MS
}

fn default_target_request_timeout_ms() -> u64 {
    DEFAULT_TARGET_REQUEST_TIMEOUT_MS
}

fn default_target_healthy_health_refresh_interval_ms() -> u64 {
    DEFAULT_TARGET_HEALTHY_REFRESH_INTERVAL_MS
}

fn default_target_unhealthy_health_refresh_interval_ms() -> u64 {
    DEFAULT_TARGET_UNHEALTHY_REFRESH_INTERVAL_MS
}

fn default_target_startup_probe_timeout_ms() -> u64 {
    DEFAULT_TARGET_STARTUP_PROBE_TIMEOUT_MS
}

fn validate_timeout_ms(target_name: &str, field: &str, value: u64) -> anyhow::Result<()> {
    anyhow::ensure!(
        value > 0,
        "target `{target_name}` timeouts.{field} must be greater than zero"
    );
    Ok(())
}

const DEFAULT_STREAMABLE_HTTP_PATH: &str = "/mcp";

fn default_streamable_http_path() -> String {
    DEFAULT_STREAMABLE_HTTP_PATH.to_string()
}

fn default_streamable_http_stateful() -> bool {
    true
}

fn deserialize_sse_interval<'de, D>(deserializer: D) -> Result<SseInterval, D::Error>
where
    D: serde::Deserializer<'de>,
{
    let millis = u64::deserialize(deserializer)?;
    Ok(if millis == 0 {
        SseInterval::Disabled
    } else {
        SseInterval::Duration(std::time::Duration::from_millis(millis))
    })
}

fn default_streamable_http_sse_keep_alive() -> SseInterval {
    SseInterval::Duration(std::time::Duration::from_millis(15_000))
}

fn default_streamable_http_sse_retry() -> SseInterval {
    SseInterval::Duration(std::time::Duration::from_millis(3_000))
}

#[cfg(test)]
mod tests;
