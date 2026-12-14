use std::collections::BTreeMap;
use std::fmt;
use std::net::SocketAddr;
use std::ops::Deref;
use std::path::{Path, PathBuf};
use std::time::Duration;

use anyhow::Context;
use remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS;
use remote_exec_host::{
    HostPortForwardLimits, HostRuntimeConfig, ProcessEnvironment, PtyMode, YieldTimeConfig,
};
use remote_exec_proto::sandbox::FilesystemSandbox;
use remote_exec_proto::transfer::TransferLimits;
use remote_exec_util::toml_config::set_top_level_string;
use serde::Deserialize;

use crate::local;
use crate::port_forward::BrokerPortForwardLimits;

pub(crate) const DEFAULT_MAX_EXEC_SESSIONS: usize = 1_000_000;
const LEGACY_REVERSE_LISTENER: &str = "default";

#[derive(Debug, Clone, Deserialize)]
pub struct BrokerConfig {
    /// Stable broker identity. Omission imports a provisioned certificate UUID,
    /// or generates/persists a UUID for plaintext and later provisioning.
    #[serde(default = "default_broker_id")]
    pub broker_id: String,
    /// Dedicated broker state directory for durable mappings. Defaults to a
    /// path derived from `broker_id`.
    #[serde(default)]
    pub state_dir: Option<PathBuf>,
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
    pub exec_output: BrokerTranscriptConfig,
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
    pub liveness: LivenessConfig,
    #[serde(default)]
    pub reverse: Option<ReverseListenerConfig>,
    #[serde(default)]
    pub reverse_listeners: BTreeMap<String, ReverseListenerConfig>,
    #[serde(default)]
    pub admin: Option<AdminConfig>,
}

#[derive(Clone, Deserialize)]
pub struct AdminConfig {
    #[serde(default)]
    pub password: Option<String>,
}

impl fmt::Debug for AdminConfig {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("AdminConfig")
            .field("password", &"<redacted>")
            .finish()
    }
}

/// Only the broker derives an omitted archive root from its state directory.
/// Keep presence here: an explicitly selected host-default path is still an
/// explicit root, and must not change when broker state_dir changes.
#[derive(Debug, Clone, Default, Deserialize)]
pub struct BrokerTranscriptConfig {
    pub dir: Option<PathBuf>,
    #[serde(flatten)]
    options: remote_exec_host::exec::transcript_store::TranscriptConfig,
}

impl BrokerTranscriptConfig {
    pub(crate) fn resolve(
        &self,
        state_dir: &Path,
    ) -> remote_exec_host::exec::transcript_store::TranscriptConfig {
        let mut config = self.options.clone();
        config.dir = self
            .dir
            .clone()
            .unwrap_or_else(|| state_dir.join("transcripts"));
        config
    }
}

impl From<remote_exec_host::exec::transcript_store::TranscriptConfig> for BrokerTranscriptConfig {
    fn from(config: remote_exec_host::exec::transcript_store::TranscriptConfig) -> Self {
        Self {
            dir: Some(config.dir.clone()),
            options: config,
        }
    }
}

#[derive(Debug, Clone, Copy, Default, Deserialize, PartialEq, Eq, PartialOrd, Ord)]
#[serde(rename_all = "lowercase")]
pub enum ReverseTransport {
    #[default]
    Tls,
    Http,
}

impl ReverseTransport {
    fn as_str(self) -> &'static str {
        match self {
            Self::Tls => "tls",
            Self::Http => "http",
        }
    }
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
    #[serde(default)]
    pub default_for_transport: bool,
    #[serde(default = "default_reverse_registration_timeout_ms")]
    pub registration_timeout_ms: u64,
    #[serde(default = "default_reverse_max_connections")]
    pub max_connections: usize,
}

impl ReverseListenerConfig {
    fn validate(&self, name: &str) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.registration_timeout_ms > 0,
            "reverse listener `{name}`: registration_timeout_ms must be greater than zero"
        );
        anyhow::ensure!(
            (1..=tokio::sync::Semaphore::MAX_PERMITS.min(u32::MAX as usize))
                .contains(&self.max_connections),
            "reverse listener `{name}`: max_connections must be between 1 and {}",
            tokio::sync::Semaphore::MAX_PERMITS.min(u32::MAX as usize)
        );
        match self.transport {
            ReverseTransport::Tls => anyhow::ensure!(
                self.tls.is_some(),
                "reverse listener `{name}` requires TLS credentials when transport = \"tls\""
            ),
            ReverseTransport::Http => {
                anyhow::ensure!(
                    self.allow_insecure_http,
                    "plain reverse listener `{name}` requires allow_insecure_http = true"
                );
                anyhow::ensure!(
                    self.tls.is_none(),
                    "reverse listener `{name}` cannot set TLS credentials when transport = \"http\""
                );
            }
        }
        Ok(())
    }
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

struct ConfigIdentityLock {
    _file: std::fs::File,
}

impl ConfigIdentityLock {
    fn acquire(config_path: &Path) -> anyhow::Result<Self> {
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

const fn default_connection_rotate_after_ms() -> u64 {
    600_000
}

pub use remote_exec_mux::LivenessConfig;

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
    pub reverse_listener: Option<String>,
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
const DEFAULT_TARGET_REQUEST_TIMEOUT_MS: u64 = 310_000;
const DEFAULT_TARGET_STARTUP_PROBE_TIMEOUT_MS: u64 = 10_000;

#[derive(Debug, Clone, Copy, Deserialize, PartialEq, Eq)]
pub struct TargetTimeoutConfig {
    #[serde(default = "default_target_connect_timeout_ms")]
    pub connect_ms: u64,
    #[serde(default = "default_target_request_timeout_ms")]
    pub request_ms: u64,
    #[serde(default = "default_target_startup_probe_timeout_ms")]
    pub startup_probe_ms: u64,
}

impl Default for TargetTimeoutConfig {
    fn default() -> Self {
        Self {
            connect_ms: DEFAULT_TARGET_CONNECT_TIMEOUT_MS,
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
}

#[derive(Debug, Clone, Deserialize)]
#[serde(untagged)]
pub enum LocalConfig {
    Remote(String),
    Embedded(Box<LocalTargetConfig>),
}

#[cfg(test)]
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
                self.ca_pem.is_none()
                    && self.client_cert_pem.is_none()
                    && self.client_key_pem.is_none(),
                "target `{name}` must configure reverse TLS credentials on its listener"
            );
            anyhow::ensure!(
                self.alternative_addresses.is_empty(),
                "target `{name}` uses reverse mode; configure alternative_addresses in the daemon reverse settings"
            );
            anyhow::ensure!(
                !self.skip_server_name_verification,
                "target `{name}` cannot set skip_server_name_verification in reverse mode"
            );
            return Ok(());
        }

        anyhow::ensure!(
            self.reverse_listener.is_none(),
            "target `{name}` can only set reverse_listener with base_url = \"reverse://\""
        );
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
        anyhow::ensure!(
            self.ca_pem.is_none()
                && self.client_cert_pem.is_none()
                && self.client_key_pem.is_none(),
            "target `{name}` cannot set TLS credentials for http:// targets"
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
    fn build_host_runtime_config(
        &self,
        broker_id: &str,
        sandbox: Option<&FilesystemSandbox>,
        enable_transfer_compression: bool,
        process_environment: &ProcessEnvironment,
    ) -> HostRuntimeConfig {
        HostRuntimeConfig {
            target: local::TARGET_NAME.to_string(),
            daemon_id: broker_id.to_string(),
            default_workdir: self.default_workdir.clone(),
            windows_posix_root: self.windows_posix_root.clone(),
            sandbox: sandbox.cloned(),
            enable_transfer_compression,
            transfer_limits: self.transfer_limits,
            max_open_sessions: DEFAULT_MAX_OPEN_SESSIONS,
            allow_login_shell: self.allow_login_shell,
            allow_exec: true,
            allow_apply_patch: true,
            pty: self.pty,
            default_shell: self.default_shell.clone(),
            yield_time: self.yield_time,
            exec_replay: self.exec_replay.clone(),
            port_forward_limits: self.port_forward_limits,
            experimental_apply_patch_target_encoding_autodetect: self
                .experimental_apply_patch_target_encoding_autodetect,
            process_environment: process_environment.clone(),
        }
    }

    pub fn host_runtime_config(
        &self,
        broker_id: &str,
        sandbox: Option<FilesystemSandbox>,
        enable_transfer_compression: bool,
    ) -> HostRuntimeConfig {
        let process_environment = ProcessEnvironment::capture_current();
        self.build_host_runtime_config(
            broker_id,
            sandbox.as_ref(),
            enable_transfer_compression,
            &process_environment,
        )
    }

    fn validate_host_runtime_config(
        &self,
        broker_id: &str,
        sandbox: Option<&FilesystemSandbox>,
        enable_transfer_compression: bool,
    ) -> anyhow::Result<()> {
        let process_environment = ProcessEnvironment::capture_current();
        self.build_host_runtime_config(
            broker_id,
            sandbox,
            enable_transfer_compression,
            &process_environment,
        )
        .validate_with_default_workdir_field("local.default_workdir")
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

    pub(crate) fn reverse_listener_configs(
        &self,
    ) -> anyhow::Result<BTreeMap<&str, &ReverseListenerConfig>> {
        anyhow::ensure!(
            !self.reverse_listeners.contains_key(LEGACY_REVERSE_LISTENER),
            "reverse listener name `{LEGACY_REVERSE_LISTENER}` is reserved for [reverse]"
        );
        let listeners: BTreeMap<_, _> = self
            .reverse_listeners
            .iter()
            .map(|(name, listener)| (name.as_str(), listener))
            .chain(
                self.reverse
                    .iter()
                    .map(|listener| (LEGACY_REVERSE_LISTENER, listener)),
            )
            .collect();
        for (&name, listener) in &listeners {
            anyhow::ensure!(
                !name.trim().is_empty(),
                "reverse listener name must not be empty"
            );
            listener.validate(name)?;
        }
        Ok(listeners)
    }

    pub(crate) fn reverse_routes<'a>(
        &'a self,
        listeners: &BTreeMap<&'a str, &ReverseListenerConfig>,
    ) -> anyhow::Result<BTreeMap<&'a str, &'a str>> {
        let mut defaults = BTreeMap::new();
        for (&name, listener) in listeners
            .iter()
            .filter(|(_, listener)| listener.default_for_transport)
        {
            if let Some(previous) = defaults.insert(listener.transport, name) {
                anyhow::bail!(
                    "reverse listeners `{previous}` and `{name}` are both default_for_transport for `{}`",
                    listener.transport.as_str()
                );
            }
        }
        if let Some(legacy) = &self.reverse {
            defaults
                .entry(legacy.transport)
                .or_insert(LEGACY_REVERSE_LISTENER);
        }

        let legacy_only = self.reverse.is_some() && self.reverse_listeners.is_empty();
        let mut routes = BTreeMap::new();
        for (target_name, target) in self
            .targets
            .iter()
            .filter(|(_, target)| target.is_reverse())
        {
            let name = if let Some(name) = target.reverse_listener.as_deref() {
                let listener = listeners.get(name).with_context(|| {
                    format!("target `{target_name}` selects unknown reverse listener `{name}`")
                })?;
                anyhow::ensure!(
                    listener.transport != ReverseTransport::Http
                        || target.allow_insecure_http
                        || legacy_only,
                    "target `{target_name}` requires allow_insecure_http = true for plain reverse listener `{name}`"
                );
                name
            } else if legacy_only {
                LEGACY_REVERSE_LISTENER
            } else {
                let transport = if target.allow_insecure_http {
                    ReverseTransport::Http
                } else {
                    ReverseTransport::Tls
                };
                match defaults.get(&transport) {
                    Some(&name) => name,
                    None => {
                        let mut matching = listeners
                            .iter()
                            .filter(|(_, listener)| listener.transport == transport);
                        let (&name, _) = matching.next().with_context(|| {
                            format!(
                                "target `{target_name}` has no reverse listener for transport `{}`",
                                transport.as_str()
                            )
                        })?;
                        anyhow::ensure!(
                            matching.next().is_none(),
                            "target `{target_name}` has multiple reverse listeners for transport `{}`; set reverse_listener or default_for_transport",
                            transport.as_str()
                        );
                        name
                    }
                }
            };
            anyhow::ensure!(
                listeners[name].transport == ReverseTransport::Tls
                    || target.pinned_server_cert_pem.is_none(),
                "target `{target_name}` certificate pin requires a TLS reverse listener"
            );
            routes.insert(target_name.as_str(), name);
        }
        Ok(routes)
    }

    pub(crate) fn validate(&self) -> anyhow::Result<()> {
        if !self.broker_id.is_empty() {
            remote_exec_proto::identity::validate_canonical_uuid(&self.broker_id, "broker_id")?;
        }
        self.mcp.validate()?;
        self.exec_output.resolve(&self.state_dir()).validate()?;
        self.port_forward_limits.validate()?;
        anyhow::ensure!(
            self.max_exec_sessions > 0,
            "max_exec_sessions must be greater than zero"
        );
        if let Some(LocalConfig::Embedded(local)) = &self.local {
            local.transfer_limits.validate()?;
        }
        self.tools.validate()?;
        self.liveness.validate()?;
        let mut seen_daemon_ids = std::collections::BTreeMap::new();
        for (name, target) in &self.targets {
            if let Some(daemon_id) = &target.expected_daemon_id {
                remote_exec_proto::identity::validate_canonical_uuid(
                    daemon_id,
                    "expected_daemon_id",
                )?;
                if let Some(previous) = seen_daemon_ids.insert(daemon_id.clone(), name) {
                    anyhow::bail!(
                        "targets `{previous}` and `{name}` both expect daemon `{daemon_id}`; two targets for the same daemon are not supported"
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
                    local.validate_host_runtime_config(
                        &self.broker_id,
                        self.host_sandbox.as_ref(),
                        self.enable_transfer_compression,
                    )?;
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
        }
        self.reverse_routes(&self.reverse_listener_configs()?)?;
        Ok(())
    }

    pub fn into_validated(mut self) -> anyhow::Result<ValidatedBrokerConfig> {
        if let Some(LocalConfig::Embedded(local)) = &mut self.local {
            remote_exec_host::config::normalize_configured_paths(
                &mut local.default_workdir,
                &mut local.windows_posix_root,
            )?;
        }
        self.validate()?;
        if self.broker_id.is_empty() {
            self.broker_id = self.initial_broker_id()?;
        }
        Ok(ValidatedBrokerConfig(self))
    }

    fn initial_broker_id(&self) -> anyhow::Result<String> {
        #[cfg(feature = "broker-tls")]
        {
            let direct = self
                .targets
                .values()
                .filter(|target| target.base_url.starts_with("https://"))
                .filter_map(|target| target.client_cert_pem.as_ref());
            let reverse = self
                .reverse
                .iter()
                .chain(self.reverse_listeners.values())
                .filter(|listener| listener.transport == ReverseTransport::Tls)
                .filter_map(|listener| listener.tls.as_ref().map(|tls| &tls.cert_pem));
            let mut identity = None;
            for path in direct.chain(reverse) {
                let pem = match std::fs::read(path) {
                    Ok(pem) => pem,
                    // Targets retry missing credentials independently. Persist a
                    // new identity if no provisioned certificate exists yet.
                    Err(error) if error.kind() == std::io::ErrorKind::NotFound => continue,
                    Err(error) => {
                        return Err(error).with_context(|| {
                            format!("reading local broker certificate {}", path.display())
                        });
                    }
                };
                let certificates = crate::broker_tls::load_certs(&pem)?;
                let id = remote_exec_pki::required_principal_id(
                    certificates
                        .first()
                        .context("broker certificate chain is empty")?
                        .as_ref(),
                    remote_exec_pki::Principal::Broker(String::new()),
                    "local broker",
                )?;
                if let Some(previous) = &identity {
                    anyhow::ensure!(
                        previous == &id,
                        "local broker certificates have different UUIDs; provision one stable broker identity"
                    );
                }
                identity = Some(id);
            }
            if let Some(identity) = identity {
                return Ok(identity);
            }
        }
        Ok(uuid::Uuid::new_v4().to_string())
    }

    pub async fn load(path: impl AsRef<std::path::Path>) -> anyhow::Result<ValidatedBrokerConfig> {
        let path = path.as_ref().to_path_buf();
        let lock_path = path.clone();
        // Another config in this directory may hold the shared lock while
        // waiting for file I/O. Waiting here must leave the executor running.
        let _lock =
            tokio::task::spawn_blocking(move || ConfigIdentityLock::acquire(&lock_path)).await??;
        let text = tokio::fs::read_to_string(&path)
            .await
            .with_context(|| format!("reading {}", path.display()))?;
        let value: toml::Value = toml::from_str(&text)?;
        anyhow::ensure!(
            value.get("health_refresh").is_none(),
            "health_refresh was removed; use liveness for connection health"
        );
        if let Some(targets) = value.get("targets").and_then(toml::Value::as_table) {
            for (name, target) in targets {
                anyhow::ensure!(
                    target
                        .get("timeouts")
                        .and_then(|timeouts| timeouts.get("transport_idle_ms"))
                        .is_none(),
                    "target `{name}` transport_idle_ms was removed; use liveness for connection health"
                );
            }
        }
        let mut config: Self = value.try_into()?;
        if config.broker_id.is_empty() {
            // Validate configured transports before consulting their credentials.
            // An existing UUID is never replaced by a certificate's UUID.
            config.validate()?;
            let broker_id = config.initial_broker_id()?;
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

fn default_target_request_timeout_ms() -> u64 {
    DEFAULT_TARGET_REQUEST_TIMEOUT_MS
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
