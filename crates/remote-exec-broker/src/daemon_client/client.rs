use std::sync::{
    Arc, RwLock,
    atomic::{AtomicBool, Ordering},
};

use remote_exec_proto::request_id::REQUEST_ID_HEADER;
use remote_exec_proto::rpc::{
    ExecResponse, ExecStartRequest, ExecWriteRequest, FileEditRequest, FileEditResponse,
    FileReadRequest, FileReadResponse, FileWriteRequest, FileWriteResponse, HealthCheckResponse,
    ImageReadRequest, ImageReadResponse, PatchApplyRequest, PatchApplyResponse, TargetInfoResponse,
};
use reqwest::header::{AUTHORIZATION, HeaderValue};

use crate::config::{TargetConfig, TargetTimeoutConfig, TargetTransportKind};
use crate::reverse_transport::ReverseTargetConnection;

use super::{
    DaemonClientError, RpcCallContext, RpcCallKind, RpcErrorDecodePolicy, decode_rpc_error,
};

const EXEC_RPC_TIMEOUT_MARGIN: std::time::Duration = std::time::Duration::from_secs(5);
const CONSECUTIVE_TIMEOUTS_BEFORE_RESET: u8 = 2;

macro_rules! trace_health_or_warn {
    ($path:expr, $($fields:tt)*) => {
        if $path == "/v1/health" {
            tracing::debug!($($fields)*);
        } else {
            tracing::warn!($($fields)*);
        }
    };
}

pub(crate) type DaemonLinkSlot =
    Arc<std::sync::RwLock<Option<Arc<crate::daemon_link::DaemonLink>>>>;

#[derive(Clone)]
pub struct DaemonClient {
    connection: Arc<DaemonConnection>,
    reverse_connection: Option<ReverseTargetConnection>,
    link: DaemonLinkSlot,
    mux_enabled: bool,
    pub(super) target_name: String,
    pub(super) base_url: String,
    pub(super) authorization: Option<HeaderValue>,
    pub(super) request_timeout: std::time::Duration,
    pub(super) health_probe_timeout: std::time::Duration,
}

#[derive(Clone)]
struct DaemonClientFactory {
    target_config: TargetConfig,
    reverse: bool,
}

impl DaemonClientFactory {
    async fn build(&self) -> anyhow::Result<reqwest::Client> {
        let timeouts = self.target_config.timeouts;
        if self.reverse {
            return apply_daemon_client_timeouts(reqwest::Client::builder(), timeouts)
                .pool_max_idle_per_host(0)
                .build()
                .map_err(anyhow::Error::from);
        }
        match self.target_config.transport_kind() {
            TargetTransportKind::Http => build_http_daemon_client(timeouts),
            TargetTransportKind::Https => {
                crate::broker_tls::build_daemon_https_client(&self.target_config).await
            }
        }
    }
}

struct DaemonConnectionState {
    client: reqwest::Client,
    generation: u64,
    consecutive_timeouts: u8,
}

struct DaemonConnection {
    state: RwLock<DaemonConnectionState>,
    recovery_lock: tokio::sync::Mutex<()>,
    factory: DaemonClientFactory,
    target_known_unhealthy: AtomicBool,
}

struct DaemonConnectionSnapshot {
    client: reqwest::Client,
    generation: u64,
}

enum TimeoutRecoveryOutcome {
    Deferred { consecutive_timeouts: u8 },
    Superseded,
    Reset,
}

impl DaemonConnection {
    fn snapshot(&self) -> DaemonConnectionSnapshot {
        let state = self.state.read().expect("daemon connection lock poisoned");
        DaemonConnectionSnapshot {
            client: state.client.clone(),
            generation: state.generation,
        }
    }

    fn record_success(&self, generation: u64) {
        let mut state = self.state.write().expect("daemon connection lock poisoned");
        if state.generation == generation {
            state.consecutive_timeouts = 0;
            self.target_known_unhealthy.store(false, Ordering::Relaxed);
        }
    }

    async fn recover_after_timeout(
        &self,
        expected_generation: Option<u64>,
    ) -> anyhow::Result<TimeoutRecoveryOutcome> {
        let _recovery_guard = self.recovery_lock.lock().await;
        let recovery_generation = {
            let mut state = self.state.write().expect("daemon connection lock poisoned");
            if expected_generation
                .is_some_and(|expected_generation| state.generation != expected_generation)
            {
                return Ok(TimeoutRecoveryOutcome::Superseded);
            }
            state.consecutive_timeouts = state.consecutive_timeouts.saturating_add(1);
            if state.consecutive_timeouts < CONSECUTIVE_TIMEOUTS_BEFORE_RESET {
                return Ok(TimeoutRecoveryOutcome::Deferred {
                    consecutive_timeouts: state.consecutive_timeouts,
                });
            }
            state.generation
        };

        let client = self.factory.build().await?;
        let mut state = self.state.write().expect("daemon connection lock poisoned");
        if state.generation != recovery_generation
            || state.consecutive_timeouts < CONSECUTIVE_TIMEOUTS_BEFORE_RESET
        {
            return Ok(TimeoutRecoveryOutcome::Superseded);
        }
        state.client = client;
        state.generation = state.generation.wrapping_add(1);
        state.consecutive_timeouts = 0;
        Ok(TimeoutRecoveryOutcome::Reset)
    }
}

#[derive(Clone, Copy)]
enum RpcRetryPolicy {
    None,
    IdempotentMetadata,
}

impl RpcRetryPolicy {
    fn should_retry(self, err: &reqwest::Error, retried: bool) -> bool {
        matches!(self, Self::IdempotentMetadata)
            && !retried
            && is_retryable_idempotent_rpc_transport_error(err)
    }
}

impl DaemonClient {
    pub async fn new(
        target_name: impl Into<String>,
        config: &TargetConfig,
        reverse_connection: Option<ReverseTargetConnection>,
        broker_id: &str,
    ) -> anyhow::Result<Self> {
        let target_name = target_name.into();
        crate::install_crypto_provider()?;
        let timeouts = config.timeouts;
        let factory = DaemonClientFactory {
            target_config: config.clone(),
            reverse: reverse_connection.is_some(),
        };
        let client = factory.build().await?;
        let authorization = config
            .http_auth
            .as_ref()
            .map(build_bearer_authorization_header)
            .transpose()?;

        let link: DaemonLinkSlot = reverse_connection
            .as_ref()
            .map(|connection| connection.mux_link())
            .unwrap_or_else(|| Arc::new(std::sync::RwLock::new(None)));
        if config.mux && reverse_connection.is_none() {
            match crate::daemon_link::DaemonLink::connect(&target_name, config, broker_id).await {
                Ok(connection) => {
                    *link.write().expect("daemon link lock poisoned") = Some(Arc::new(connection));
                    spawn_forward_reconnect(
                        link.clone(),
                        target_name.clone(),
                        config.clone(),
                        broker_id.to_string(),
                    );
                }
                Err(error) => {
                    tracing::warn!(
                        target = %target_name,
                        %error,
                        "daemon mux connection failed; waiting for reconnect"
                    );
                    spawn_forward_reconnect(
                        link.clone(),
                        target_name.clone(),
                        config.clone(),
                        broker_id.to_string(),
                    );
                }
            }
        }

        Ok(Self {
            connection: Arc::new(DaemonConnection {
                state: RwLock::new(DaemonConnectionState {
                    client,
                    generation: 0,
                    consecutive_timeouts: 0,
                }),
                recovery_lock: tokio::sync::Mutex::new(()),
                factory,
                target_known_unhealthy: AtomicBool::new(false),
            }),
            base_url: reverse_connection.as_ref().map_or_else(
                || config.base_url.clone(),
                |connection| connection.base_url().into(),
            ),
            reverse_connection,
            mux_enabled: config.mux,
            link,
            target_name,
            authorization,
            request_timeout: timeouts.request_timeout(),
            health_probe_timeout: timeouts.startup_probe_timeout(),
        })
    }

    #[cfg(test)]
    pub(crate) fn from_test_client(
        client: reqwest::Client,
        base_url: String,
        authorization: Option<HeaderValue>,
        request_timeout: std::time::Duration,
        health_probe_timeout: std::time::Duration,
    ) -> Self {
        let defaults = TargetTimeoutConfig::default();
        let target_config = TargetConfig {
            base_url: base_url.clone(),
            http_auth: None,
            timeouts: TargetTimeoutConfig {
                connect_ms: defaults.connect_ms,
                read_ms: defaults.read_ms,
                request_ms: request_timeout.as_millis() as u64,
                startup_probe_ms: health_probe_timeout.as_millis() as u64,
            },
            ca_pem: None,
            client_cert_pem: None,
            client_key_pem: None,
            allow_insecure_http: true,
            skip_server_name_verification: false,
            pinned_server_cert_pem: None,
            expected_daemon_name: None,
            mux: false,
        };
        Self {
            connection: Arc::new(DaemonConnection {
                state: RwLock::new(DaemonConnectionState {
                    client,
                    generation: 0,
                    consecutive_timeouts: 0,
                }),
                recovery_lock: tokio::sync::Mutex::new(()),
                factory: DaemonClientFactory {
                    target_config,
                    reverse: false,
                },
                target_known_unhealthy: AtomicBool::new(false),
            }),
            reverse_connection: None,
            link: Arc::new(std::sync::RwLock::new(None)),
            mux_enabled: false,
            target_name: remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET.to_string(),
            base_url,
            authorization,
            request_timeout,
            health_probe_timeout,
        }
    }

    pub(crate) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.link
            .read()
            .expect("daemon link lock poisoned")
            .clone()
            .filter(|link| !link.is_closed())
    }

    fn rpc_link(&self) -> Result<Option<Arc<crate::daemon_link::DaemonLink>>, DaemonClientError> {
        match self.daemon_link() {
            Some(link) => Ok(Some(link)),
            None if self.mux_enabled => Err(DaemonClientError::Transport(anyhow::anyhow!(
                "daemon mux connection is reconnecting"
            ))),
            None => Ok(None),
        }
    }

    fn mux_enabled(&self) -> bool {
        self.mux_enabled || self.reverse_connection.is_some()
    }

    /// Open the local endpoint's transcript sink for one public session.
    pub(crate) async fn open_transcript_sink(
        &self,
        public_session_id: &str,
    ) -> Result<
        Option<(
            remote_exec_mux::MuxStream,
            remote_exec_proto::wire_contract::TranscriptOpenResult,
        )>,
        DaemonClientError,
    > {
        match self.daemon_link() {
            Some(link) if link.supports_transcript_sink() => {
                link.open_transcript_sink(public_session_id).await
            }
            Some(_) => Ok(None),
            None if self.mux_enabled() => Err(DaemonClientError::Transport(anyhow::anyhow!(
                "daemon mux connection is reconnecting"
            ))),
            None => Ok(None),
        }
    }

    /// Rotate the mux connection when it is old enough and no RPC is in flight.
    pub(crate) fn rotate_connection_if_idle(&self, min_age: std::time::Duration) -> bool {
        if self.reverse_connection.is_some() {
            return false;
        }
        let Some(link) = self.daemon_link() else {
            return false;
        };
        if link.age() < min_age || !link.is_idle() {
            return false;
        }
        link.request_rotation();
        true
    }

    /// Attach to a live session's output stream. HTTP-only targets cannot stream.
    pub(crate) async fn attach_exec(
        &self,
        attach: &remote_exec_proto::wire_contract::ExecAttach,
    ) -> Result<Option<crate::exec_stream::ExecStream>, DaemonClientError> {
        match self.daemon_link() {
            Some(link) if link.supports_exec_stream() => link.attach_exec(attach).await.map(Some),
            Some(_) => Ok(None),
            None if self.mux_enabled() => Err(DaemonClientError::Transport(anyhow::anyhow!(
                "daemon mux connection is reconnecting"
            ))),
            None => Ok(None),
        }
    }

    pub async fn target_info(&self) -> Result<TargetInfoResponse, DaemonClientError> {
        if let Some(link) = self.rpc_link()? {
            return link.target_info().await;
        }
        self.post_idempotent("/v1/target-info", &serde_json::json!({}))
            .await
    }

    pub async fn health(&self) -> Result<HealthCheckResponse, DaemonClientError> {
        if let Some(link) = self.rpc_link()? {
            return link.health().await;
        }
        self.post_idempotent("/v1/health", &serde_json::json!({}))
            .await
    }

    pub fn health_probe_timeout(&self) -> std::time::Duration {
        self.health_probe_timeout
    }

    pub(crate) fn set_target_known_unhealthy(&self, target_known_unhealthy: bool) {
        self.connection
            .target_known_unhealthy
            .store(target_known_unhealthy, Ordering::Relaxed);
    }

    fn target_known_unhealthy(&self) -> bool {
        self.connection
            .target_known_unhealthy
            .load(Ordering::Relaxed)
    }

    pub async fn exec_start(
        &self,
        req: &ExecStartRequest,
    ) -> Result<ExecResponse, DaemonClientError> {
        if let Some(link) = self.rpc_link()? {
            return link
                .exec_start(req, self.exec_rpc_timeout(req.yield_time_ms))
                .await;
        }
        self.post_with_timeout(
            "/v1/exec/start",
            req,
            self.exec_rpc_timeout(req.yield_time_ms),
        )
        .await
    }

    pub async fn exec_write(
        &self,
        req: &ExecWriteRequest,
    ) -> Result<ExecResponse, DaemonClientError> {
        if let Some(link) = self.rpc_link()? {
            return link
                .exec_write(req, self.exec_rpc_timeout(req.yield_time_ms))
                .await;
        }
        self.post_with_timeout(
            "/v1/exec/write",
            req,
            self.exec_rpc_timeout(req.yield_time_ms),
        )
        .await
    }

    pub async fn patch_apply(
        &self,
        req: &PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        if let Some(link) = self.rpc_link()? {
            return link.patch_apply(req).await;
        }
        self.post("/v1/patch/apply", req).await
    }

    pub async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<ImageReadResponse, DaemonClientError> {
        if let Some(link) = self.rpc_link()? {
            return link.image_read(req).await;
        }
        self.post("/v1/image/read", req).await
    }

    pub async fn file_read(
        &self,
        req: &FileReadRequest,
    ) -> Result<FileReadResponse, DaemonClientError> {
        if let Some(link) = self.rpc_link()? {
            return link.file_read(req).await;
        }
        self.post("/v1/file/read", req).await
    }

    pub async fn file_write(
        &self,
        req: &FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        if let Some(link) = self.rpc_link()? {
            return link.file_write(req).await;
        }
        self.post("/v1/file/write", req).await
    }

    pub async fn file_edit(
        &self,
        req: &FileEditRequest,
    ) -> Result<FileEditResponse, DaemonClientError> {
        if let Some(link) = self.rpc_link()? {
            return link.file_edit(req).await;
        }
        self.post("/v1/file/edit", req).await
    }

    pub(super) async fn post<Req, Resp>(
        &self,
        path: &str,
        body: &Req,
    ) -> Result<Resp, DaemonClientError>
    where
        Req: serde::Serialize + ?Sized,
        Resp: serde::de::DeserializeOwned,
    {
        self.post_with_retry_policy_and_timeout(
            path,
            body,
            RpcRetryPolicy::None,
            self.request_timeout,
        )
        .await
    }

    async fn post_with_timeout<Req, Resp>(
        &self,
        path: &str,
        body: &Req,
        timeout: std::time::Duration,
    ) -> Result<Resp, DaemonClientError>
    where
        Req: serde::Serialize + ?Sized,
        Resp: serde::de::DeserializeOwned,
    {
        self.post_with_retry_policy_and_timeout(path, body, RpcRetryPolicy::None, timeout)
            .await
    }

    async fn post_idempotent<Req, Resp>(
        &self,
        path: &str,
        body: &Req,
    ) -> Result<Resp, DaemonClientError>
    where
        Req: serde::Serialize + ?Sized,
        Resp: serde::de::DeserializeOwned,
    {
        self.post_with_retry_policy_and_timeout(
            path,
            body,
            RpcRetryPolicy::IdempotentMetadata,
            self.request_timeout,
        )
        .await
    }

    async fn post_with_retry_policy_and_timeout<Req, Resp>(
        &self,
        path: &str,
        body: &Req,
        retry_policy: RpcRetryPolicy,
        timeout: std::time::Duration,
    ) -> Result<Resp, DaemonClientError>
    where
        Req: serde::Serialize + ?Sized,
        Resp: serde::de::DeserializeOwned,
    {
        let started = std::time::Instant::now();
        let connection = self.connection.snapshot();
        let context = RpcCallContext::path(
            &self.target_name,
            &self.base_url,
            started,
            RpcCallKind::Rpc,
            path,
        );
        tracing::debug!(
            target = %self.target_name,
            base_url = %self.base_url,
            path,
            "sending daemon rpc"
        );
        let result = tokio::time::timeout(timeout, async {
            let mut retried = false;
            let response = loop {
                let response = self
                    .request_with_client(&connection.client, path)
                    .json(body)
                    .send()
                    .await;
                match response {
                    Ok(response) => {
                        if !response.status().is_success() {
                            self.connection.record_success(connection.generation);
                        }
                        break self
                            .ensure_success(response, RpcErrorDecodePolicy::Strict, |status| {
                                context.log_status_error(status)
                            })
                            .await?;
                    }
                    Err(err) if retry_policy.should_retry(&err, retried) => {
                        retried = true;
                        tracing::debug!(
                            target = %self.target_name,
                            base_url = %self.base_url,
                            path,
                            error = %err,
                            "retrying idempotent daemon rpc after request transport failure"
                        );
                    }
                    Err(err) => {
                        context.log_transport_error(&err);
                        if err.is_timeout() {
                            let recovery = self
                                .recover_connection_after_timeout(path, Some(connection.generation))
                                .await;
                            return Err(DaemonClientError::Transport(anyhow::anyhow!(
                                "daemon rpc `{path}` timed out; {recovery}"
                            )));
                        }
                        return Err(DaemonClientError::Transport(err.into()));
                    }
                }
            };

            let decoded = self
                .decode_json_response(
                    response,
                    connection.generation,
                    path,
                    |err| context.log_read_error(err),
                    |err| context.log_decode_error(err),
                )
                .await?;
            context.log_completed();
            Ok(decoded)
        })
        .await;

        match result {
            Ok(result) => result,
            Err(_) => {
                let timeout_ms = timeout.as_millis() as u64;
                let elapsed_ms = started.elapsed().as_millis() as u64;
                trace_health_or_warn!(
                    path,
                    target = %self.target_name,
                    base_url = %self.base_url,
                    path,
                    elapsed_ms,
                    timeout_ms,
                    "daemon rpc timed out"
                );
                let recovery = self
                    .recover_connection_after_timeout(path, Some(connection.generation))
                    .await;
                Err(DaemonClientError::Transport(anyhow::anyhow!(
                    "daemon rpc `{path}` timed out after {timeout_ms} ms; {recovery}"
                )))
            }
        }
    }

    fn exec_rpc_timeout(&self, yield_time_ms: Option<u64>) -> std::time::Duration {
        let Some(yield_time_ms) = yield_time_ms else {
            return self.request_timeout;
        };
        let requested =
            std::time::Duration::from_millis(yield_time_ms).saturating_add(EXEC_RPC_TIMEOUT_MARGIN);
        self.request_timeout.max(requested)
    }

    pub(super) async fn send_request_with_policy<Send, LogTransport, LogStatus>(
        &self,
        send: Send,
        connection_generation: u64,
        operation: &str,
        decode_policy: RpcErrorDecodePolicy,
        log_transport_error: LogTransport,
        log_status_error: LogStatus,
    ) -> Result<reqwest::Response, DaemonClientError>
    where
        Send: std::future::Future<Output = Result<reqwest::Response, reqwest::Error>>,
        LogTransport: FnOnce(&reqwest::Error),
        LogStatus: FnOnce(reqwest::StatusCode),
    {
        let response = match send.await {
            Ok(response) => {
                if !response.status().is_success() {
                    self.connection.record_success(connection_generation);
                }
                response
            }
            Err(err) => {
                log_transport_error(&err);
                if err.is_timeout() {
                    let recovery = self
                        .recover_connection_after_timeout(operation, Some(connection_generation))
                        .await;
                    return Err(DaemonClientError::Transport(anyhow::anyhow!(
                        "{operation} timed out; {recovery}"
                    )));
                }
                return Err(DaemonClientError::Transport(err.into()));
            }
        };
        self.ensure_success(response, decode_policy, log_status_error)
            .await
    }

    pub(super) async fn decode_json_response<Resp, LogRead, LogDecode>(
        &self,
        response: reqwest::Response,
        connection_generation: u64,
        operation: &str,
        log_read_error: LogRead,
        log_decode_error: LogDecode,
    ) -> Result<Resp, DaemonClientError>
    where
        Resp: serde::de::DeserializeOwned,
        LogRead: FnOnce(&reqwest::Error),
        LogDecode: FnOnce(&serde_json::Error),
    {
        let bytes = match response.bytes().await {
            Ok(bytes) => bytes,
            Err(err) => {
                log_read_error(&err);
                if err.is_timeout() {
                    let recovery = self
                        .recover_connection_after_timeout(operation, Some(connection_generation))
                        .await;
                    return Err(DaemonClientError::Transport(anyhow::anyhow!(
                        "{operation} timed out while reading the response body; {recovery}"
                    )));
                }
                return Err(DaemonClientError::Decode(err.into()));
            }
        };
        self.connection.record_success(connection_generation);
        serde_json::from_slice(&bytes).map_err(|err| {
            log_decode_error(&err);
            DaemonClientError::Decode(err.into())
        })
    }

    async fn ensure_success<Log>(
        &self,
        response: reqwest::Response,
        decode_policy: RpcErrorDecodePolicy,
        log_error: Log,
    ) -> Result<reqwest::Response, DaemonClientError>
    where
        Log: FnOnce(reqwest::StatusCode),
    {
        if response.status().is_success() {
            return Ok(response);
        }

        log_error(response.status());
        Err(decode_rpc_error(response, decode_policy).await)
    }

    pub(super) fn rpc_transport_error(
        &self,
        path: &str,
        started: std::time::Instant,
        err: reqwest::Error,
    ) -> DaemonClientError {
        let elapsed_ms = started.elapsed().as_millis() as u64;
        trace_health_or_warn!(
            path,
            target = %self.target_name,
            base_url = %self.base_url,
            path,
            elapsed_ms,
            error = %err,
            "daemon rpc transport failed"
        );
        DaemonClientError::Transport(err.into())
    }

    pub(crate) async fn recover_connection_after_timeout(
        &self,
        operation: &str,
        expected_generation: Option<u64>,
    ) -> String {
        match self
            .connection
            .recover_after_timeout(expected_generation)
            .await
        {
            Ok(TimeoutRecoveryOutcome::Deferred {
                consecutive_timeouts,
            }) => {
                tracing::debug!(
                    target = %self.target_name,
                    base_url = %self.base_url,
                    operation,
                    consecutive_timeouts,
                    "retained daemon connections after isolated timeout"
                );
                format!(
                    "connection was retained after {consecutive_timeouts} consecutive timeout; request was not replayed"
                )
            }
            Ok(TimeoutRecoveryOutcome::Superseded) => {
                "connection recovery was already completed or no longer needed; request was not replayed"
                    .to_string()
            }
            Ok(TimeoutRecoveryOutcome::Reset) => {
                let dropped_reverse_lanes = if let Some(reverse) = &self.reverse_connection {
                    reverse.reset_idle_connections().await
                } else {
                    0
                };
                if self.target_known_unhealthy() {
                    tracing::debug!(
                        target = %self.target_name,
                        base_url = %self.base_url,
                        operation,
                        dropped_reverse_lanes,
                        "reset daemon connection after timeout"
                    );
                } else {
                    tracing::warn!(
                        target = %self.target_name,
                        base_url = %self.base_url,
                        operation,
                        dropped_reverse_lanes,
                        "reset daemon connection after timeout"
                    );
                }
                "connection was reset; request was not replayed".to_string()
            }
            Err(err) => {
                tracing::warn!(
                    target = %self.target_name,
                    base_url = %self.base_url,
                    operation,
                    error = %err,
                    "failed to reset daemon connection after timeout"
                );
                format!("connection reset failed: {err}; request was not replayed")
            }
        }
    }

    #[cfg(test)]
    pub(super) fn request(&self, path: &str) -> reqwest::RequestBuilder {
        let connection = self.connection.snapshot();
        self.request_with_client(&connection.client, path)
    }

    pub(super) fn request_with_generation(&self, path: &str) -> (reqwest::RequestBuilder, u64) {
        let connection = self.connection.snapshot();
        (
            self.request_with_client(&connection.client, path),
            connection.generation,
        )
    }

    pub(super) fn record_connection_success(&self, generation: u64) {
        self.connection.record_success(generation);
    }

    #[cfg(test)]
    pub(crate) fn connection_reset_warnings_enabled(&self) -> bool {
        !self.target_known_unhealthy()
    }

    fn request_with_client(&self, client: &reqwest::Client, path: &str) -> reqwest::RequestBuilder {
        let request_id = crate::request_context::current_request_id().unwrap_or_default();
        let mut request = client
            .post(format!("{}{}", self.base_url, path))
            .header(REQUEST_ID_HEADER, request_id.as_str());
        if let Some(authorization) = &self.authorization {
            request = request.header(AUTHORIZATION, authorization.clone());
        }
        request
    }
}

fn build_bearer_authorization_header(
    http_auth: &crate::config::HttpAuthConfig,
) -> anyhow::Result<HeaderValue> {
    HeaderValue::from_str(&http_auth.authorization_header_value()).map_err(anyhow::Error::from)
}

fn spawn_forward_reconnect(
    slot: DaemonLinkSlot,
    target_name: String,
    config: TargetConfig,
    broker_id: String,
) {
    const MIN_BACKOFF: std::time::Duration = std::time::Duration::from_millis(200);
    const MAX_BACKOFF: std::time::Duration = std::time::Duration::from_secs(10);
    const PING_INTERVAL: std::time::Duration = std::time::Duration::from_secs(10);
    const MISSED_PONGS_BEFORE_DEAD: u8 = 3;

    tokio::spawn(async move {
        let mut backoff = MIN_BACKOFF;
        loop {
            let link = slot.read().expect("daemon link lock poisoned").clone();
            if let Some(link) = link {
                let mut state = link.state();
                let mut interval = tokio::time::interval(PING_INTERVAL);
                interval.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
                interval.tick().await;
                let mut missed = 0u8;
                loop {
                    tokio::select! {
                        _ = link.rotation_requested() => {
                            tracing::info!(target = %target_name, "rotating daemon mux connection");
                            *slot.write().expect("daemon link lock poisoned") = None;
                            break;
                        }
                        changed = state.changed() => {
                            if changed.is_err()
                                || matches!(&*state.borrow(), remote_exec_mux::MuxState::Closed(_))
                            {
                                break;
                            }
                        }
                        _ = interval.tick() => {
                            if link.ping().await.is_err() {
                                missed = missed.saturating_add(1);
                                if missed >= MISSED_PONGS_BEFORE_DEAD {
                                    tracing::warn!(
                                        target = %target_name,
                                        "daemon mux missed control pongs; reconnecting"
                                    );
                                    *slot.write().expect("daemon link lock poisoned") = None;
                                    break;
                                }
                            } else {
                                missed = 0;
                            }
                        }
                    }
                }
            }

            let pause = jittered(backoff);
            tokio::time::sleep(pause).await;
            match crate::daemon_link::DaemonLink::connect(&target_name, &config, &broker_id).await {
                Ok(connection) => {
                    *slot.write().expect("daemon link lock poisoned") = Some(Arc::new(connection));
                    backoff = MIN_BACKOFF;
                    tracing::info!(target = %target_name, "daemon mux reconnected");
                }
                Err(error) => {
                    backoff = backoff.saturating_mul(2).min(MAX_BACKOFF);
                    tracing::debug!(
                        target = %target_name,
                        %error,
                        retry_in_ms = pause.as_millis(),
                        "daemon mux reconnect failed"
                    );
                }
            }
        }
    });
}

fn jittered(backoff: std::time::Duration) -> std::time::Duration {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|duration| duration.subsec_nanos())
        .unwrap_or(0);
    let factor = 0.8 + (nanos % 400) as f64 / 1000.0;
    backoff.mul_f64(factor)
}

pub(crate) fn apply_daemon_client_timeouts(
    builder: reqwest::ClientBuilder,
    timeouts: TargetTimeoutConfig,
) -> reqwest::ClientBuilder {
    builder
        .connect_timeout(timeouts.connect_timeout())
        .read_timeout(timeouts.read_timeout())
}

fn build_http_daemon_client(timeouts: TargetTimeoutConfig) -> anyhow::Result<reqwest::Client> {
    apply_daemon_client_timeouts(reqwest::Client::builder(), timeouts)
        .build()
        .map_err(anyhow::Error::from)
}

fn is_retryable_idempotent_rpc_transport_error(err: &reqwest::Error) -> bool {
    err.is_request() && !err.is_connect() && !err.is_timeout() && !err.is_builder()
}
