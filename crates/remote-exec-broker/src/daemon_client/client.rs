use std::sync::{
    Arc,
    atomic::{AtomicBool, Ordering},
};
use std::time::Duration;

use remote_exec_mux::RpcOperation;
use remote_exec_proto::rpc::{
    ExecResponse, ExecStartRequest, ExecWriteRequest, FileEditRequest, FileEditResponse,
    FileReadRequest, FileReadResponse, FileWriteRequest, FileWriteResponse, HealthCheckResponse,
    ImageReadRequest, ImageReadResponse, PatchApplyRequest, PatchApplyResponse, TargetInfoResponse,
};

use crate::config::{LivenessConfig, TargetConfig};
use crate::reverse_transport::ReverseTargetConnection;

use super::DaemonClientError;

const EXEC_RPC_TIMEOUT_MARGIN: Duration = Duration::from_secs(5);

pub(crate) type DaemonLinkSlot =
    Arc<std::sync::RwLock<Option<Arc<crate::daemon_link::DaemonLink>>>>;

/// Broker-side client for one mux-connected daemon.
#[derive(Clone)]
pub struct DaemonClient {
    link: DaemonLinkSlot,
    reverse: bool,
    target_name: String,
    request_timeout: Duration,
    health_probe_timeout: Duration,
    target_known_unhealthy: Arc<AtomicBool>,
}

impl DaemonClient {
    pub async fn new(
        target_name: impl Into<String>,
        config: &TargetConfig,
        reverse_connection: Option<ReverseTargetConnection>,
        broker_id: &str,
        liveness: LivenessConfig,
    ) -> anyhow::Result<Self> {
        let target_name = target_name.into();
        #[cfg(not(feature = "broker-tls"))]
        anyhow::ensure!(
            !config.base_url.starts_with("https://"),
            "https:// support requires the remote-exec-broker `broker-tls` Cargo feature"
        );
        crate::install_crypto_provider()?;
        let timeouts = config.timeouts;
        let reverse = reverse_connection.is_some();
        let link: DaemonLinkSlot = reverse_connection
            .as_ref()
            .map(|connection| connection.mux_link())
            .unwrap_or_else(|| Arc::new(std::sync::RwLock::new(None)));
        if !reverse {
            match crate::daemon_link::DaemonLink::connect(&target_name, config, broker_id).await {
                Ok(connection) => {
                    *link.write().expect("daemon link lock poisoned") = Some(Arc::new(connection));
                    spawn_forward_reconnect(
                        link.clone(),
                        target_name.clone(),
                        config.clone(),
                        broker_id.to_string(),
                        liveness,
                        timeouts.transport_idle_timeout(),
                    );
                }
                Err(error) => {
                    if error.is_connection_rejected() {
                        tracing::error!(
                            target = %target_name,
                            %error,
                            "daemon address scan failed after a candidate rejection; waiting for reconnect"
                        );
                    } else {
                        tracing::warn!(
                            target = %target_name,
                            %error,
                            "daemon mux connection failed; waiting for reconnect"
                        );
                    }
                    spawn_forward_reconnect(
                        link.clone(),
                        target_name.clone(),
                        config.clone(),
                        broker_id.to_string(),
                        liveness,
                        timeouts.transport_idle_timeout(),
                    );
                }
            }
        } else {
            spawn_reverse_link_supervisor(
                link.clone(),
                target_name.clone(),
                liveness,
                timeouts.transport_idle_timeout(),
            );
        }

        Ok(Self {
            link,
            reverse,
            target_name,
            request_timeout: timeouts.request_timeout(),
            health_probe_timeout: timeouts.startup_probe_timeout(),
            target_known_unhealthy: Arc::new(AtomicBool::new(false)),
        })
    }

    pub(crate) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.link
            .read()
            .expect("daemon link lock poisoned")
            .clone()
            .filter(|link| !link.is_closed())
    }

    fn rpc_link(&self) -> Result<Arc<crate::daemon_link::DaemonLink>, DaemonClientError> {
        self.daemon_link().ok_or_else(|| {
            DaemonClientError::Transport(anyhow::anyhow!(
                "daemon mux connection to `{}` is reconnecting",
                self.target_name
            ))
        })
    }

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
        let link = self.rpc_link()?;
        if link.supports_transcript_sink() {
            link.open_transcript_sink(public_session_id).await
        } else {
            Ok(None)
        }
    }

    /// Rotate the mux connection when it is old enough and no RPC is in flight.
    pub(crate) fn rotate_connection_if_idle(&self, min_age: Duration) -> bool {
        if self.reverse {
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

    pub(crate) async fn attach_exec(
        &self,
        attach: &remote_exec_proto::wire_contract::ExecAttach,
    ) -> Result<Option<crate::exec_stream::ExecStream>, DaemonClientError> {
        let link = self.rpc_link()?;
        if link.supports_exec_stream() {
            link.attach_exec(attach).await.map(Some)
        } else {
            Ok(None)
        }
    }

    pub async fn target_info(&self) -> Result<TargetInfoResponse, DaemonClientError> {
        self.rpc_link()?.target_info(self.request_timeout).await
    }

    pub async fn health(&self) -> Result<HealthCheckResponse, DaemonClientError> {
        self.rpc_link()?.health().await
    }

    pub fn health_probe_timeout(&self) -> Duration {
        self.health_probe_timeout
    }

    pub(crate) fn set_target_known_unhealthy(&self, target_known_unhealthy: bool) {
        self.target_known_unhealthy
            .store(target_known_unhealthy, Ordering::Relaxed);
    }

    pub async fn exec_start(
        &self,
        req: &ExecStartRequest,
    ) -> Result<ExecResponse, DaemonClientError> {
        self.rpc_link()?
            .exec_start(req, self.exec_rpc_timeout(req.yield_time_ms))
            .await
    }

    pub async fn exec_write(
        &self,
        req: &ExecWriteRequest,
    ) -> Result<ExecResponse, DaemonClientError> {
        self.rpc_link()?
            .exec_write(req, self.exec_rpc_timeout(req.yield_time_ms))
            .await
    }

    pub async fn exec_terminate(
        &self,
        request: &remote_exec_proto::wire_contract::ExecTerminateRequest,
    ) -> Result<remote_exec_proto::wire_contract::ExecTerminateResponse, DaemonClientError> {
        self.rpc_link()?
            .exec_terminate(request, self.request_timeout)
            .await
    }

    pub async fn patch_apply(
        &self,
        req: &PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        self.rpc_link()?
            .rpc_with_timeout(RpcOperation::PatchApply, req, self.request_timeout)
            .await
    }

    pub async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<ImageReadResponse, DaemonClientError> {
        self.rpc_link()?
            .rpc_with_timeout(RpcOperation::ImageRead, req, self.request_timeout)
            .await
    }

    pub async fn file_read(
        &self,
        req: &FileReadRequest,
    ) -> Result<FileReadResponse, DaemonClientError> {
        self.rpc_link()?
            .rpc_with_timeout(RpcOperation::FileRead, req, self.request_timeout)
            .await
    }

    pub async fn file_write(
        &self,
        req: &FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        self.rpc_link()?
            .rpc_with_timeout(RpcOperation::FileWrite, req, self.request_timeout)
            .await
    }

    pub async fn file_edit(
        &self,
        req: &FileEditRequest,
    ) -> Result<FileEditResponse, DaemonClientError> {
        self.rpc_link()?
            .rpc_with_timeout(RpcOperation::FileEdit, req, self.request_timeout)
            .await
    }

    fn exec_rpc_timeout(&self, yield_time_ms: Option<u64>) -> Duration {
        let Some(yield_time_ms) = yield_time_ms else {
            return self.request_timeout;
        };
        let requested =
            Duration::from_millis(yield_time_ms).saturating_add(EXEC_RPC_TIMEOUT_MARGIN);
        self.request_timeout.max(requested)
    }

    pub(crate) async fn recover_connection_after_timeout(&self, operation: &str) -> String {
        if let Some(link) = self.daemon_link() {
            link.request_rotation();
        }
        if self.target_known_unhealthy.load(Ordering::Relaxed) {
            tracing::debug!(
                target = %self.target_name,
                operation,
                "requested daemon mux rotation after timeout"
            );
        } else {
            tracing::warn!(
                target = %self.target_name,
                operation,
                "requested daemon mux rotation after timeout"
            );
        }
        "connection was rotated; request was not replayed".to_string()
    }

    pub(crate) fn request_reconnect(&self) {
        if let Some(link) = self.daemon_link() {
            link.request_rotation();
        }
    }
}

fn spawn_forward_reconnect(
    slot: DaemonLinkSlot,
    target_name: String,
    config: TargetConfig,
    broker_id: String,
    liveness: LivenessConfig,
    transport_idle: Option<Duration>,
) {
    const MIN_BACKOFF: Duration = Duration::from_millis(200);
    const MAX_BACKOFF: Duration = Duration::from_secs(10);

    tokio::spawn(async move {
        let mut backoff = MIN_BACKOFF;
        loop {
            let link = slot.read().expect("daemon link lock poisoned").clone();
            if let Some(link) = link {
                supervise_link(&slot, &link, &target_name, liveness, transport_idle, true).await;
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

async fn supervise_link(
    slot: &DaemonLinkSlot,
    link: &Arc<crate::daemon_link::DaemonLink>,
    target_name: &str,
    liveness: LivenessConfig,
    transport_idle: Option<Duration>,
    allow_rotation: bool,
) {
    let mut state = link.state();
    let mut interval = tokio::time::interval(liveness.interval());
    interval.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    interval.tick().await;
    let mut missed = 0u32;
    let mut last_read = link.read_bytes();
    let mut last_read_at = std::time::Instant::now();
    loop {
        tokio::select! {
            _ = link.rotation_requested(), if allow_rotation => {
                if !link.is_idle() {
                    tracing::debug!(
                        target = %target_name,
                        "deferred daemon mux rotation because a non-resumable operation became active"
                    );
                    continue;
                }
                tracing::info!(target = %target_name, "rotating daemon mux connection");
                clear_link(slot, link);
                return;
            }
            changed = state.changed() => {
                if changed.is_err()
                    || matches!(&*state.borrow(), remote_exec_mux::MuxState::Closed(_))
                {
                    return;
                }
            }
            _ = interval.tick() => {
                let read = link.read_bytes();
                if read != last_read {
                    last_read = read;
                    last_read_at = std::time::Instant::now();
                } else if let Some(idle) = transport_idle {
                    if last_read_at.elapsed() >= idle {
                        tracing::warn!(
                            target = %target_name,
                            idle_ms = idle.as_millis(),
                            "daemon mux transport was idle; reconnecting"
                        );
                        clear_link(slot, link);
                        return;
                    }
                }
                match link.ping_with_timeout(liveness.timeout()).await {
                    Ok(()) => missed = 0,
                    Err(_) => {
                        missed = missed.saturating_add(1);
                        if missed >= liveness.missed_pongs {
                            tracing::warn!(
                                target = %target_name,
                                missed,
                                "daemon mux missed control pongs; reconnecting"
                            );
                            clear_link(slot, link);
                            return;
                        }
                    }
                }
            }
        }
    }
}

fn clear_link(slot: &DaemonLinkSlot, link: &Arc<crate::daemon_link::DaemonLink>) {
    let mut guard = slot.write().expect("daemon link lock poisoned");
    if guard
        .as_ref()
        .is_some_and(|current| Arc::ptr_eq(current, link))
    {
        *guard = None;
    }
}

fn spawn_reverse_link_supervisor(
    slot: DaemonLinkSlot,
    target_name: String,
    liveness: LivenessConfig,
    transport_idle: Option<Duration>,
) {
    tokio::spawn(async move {
        loop {
            let link = slot.read().expect("daemon link lock poisoned").clone();
            if let Some(link) = link {
                supervise_link(&slot, &link, &target_name, liveness, transport_idle, true).await;
            }
            tokio::time::sleep(liveness.interval()).await;
        }
    });
}

fn jittered(backoff: Duration) -> Duration {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|duration| duration.subsec_nanos())
        .unwrap_or(0);
    let factor = 0.8 + (nanos % 400) as f64 / 1000.0;
    backoff.mul_f64(factor)
}
