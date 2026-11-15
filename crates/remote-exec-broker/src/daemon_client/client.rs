use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::RpcOperation;
use remote_exec_proto::rpc::{
    ExecControlResponse, ExecStartRequest, ExecWriteRequest, FileEditRequest, FileEditResponse,
    FileReadRequest, FileReadResponse, FileWriteRequest, FileWriteResponse, ImageReadRequest,
    ImageReadResponse, PatchApplyRequest, PatchApplyResponse, TargetInfoResponse,
};
use tokio_util::sync::CancellationToken;

use super::{ConnectionSnapshot, DaemonClientError, DaemonLinkSlot};
use crate::config::{LivenessConfig, TargetConfig};
use crate::reverse_transport::ReverseTargetConnection;
use crate::target::CachedTargetHealthStatus;

struct ConnectionLifetime(CancellationToken);
impl Drop for ConnectionLifetime {
    fn drop(&mut self) {
        self.0.cancel();
    }
}

#[derive(Clone)]
pub struct DaemonClient {
    link: DaemonLinkSlot,
    reverse: bool,
    target_name: String,
    request_timeout: Duration,
    _lifetime: Arc<ConnectionLifetime>,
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
        let reverse = reverse_connection.is_some();
        let slot = reverse_connection
            .as_ref()
            .map(|connection| connection.mux_link())
            .unwrap_or_default();
        let cancel = CancellationToken::new();
        if reverse {
            spawn_reverse_link_supervisor(
                slot.clone(),
                target_name.clone(),
                liveness,
                cancel.clone(),
            );
        } else {
            match crate::daemon_link::DaemonLink::connect(&target_name, config, broker_id).await {
                Ok(link) => slot.install(Arc::new(link)),
                Err(error) => {
                    log_connect_error(&target_name, &error, true);
                    slot.unavailable();
                }
            }
            spawn_forward_reconnect(
                slot.clone(),
                target_name.clone(),
                config.clone(),
                broker_id.to_string(),
                liveness,
                cancel.clone(),
            );
        }
        Ok(Self {
            link: slot,
            reverse,
            target_name,
            request_timeout: config.timeouts.request_timeout(),
            _lifetime: Arc::new(ConnectionLifetime(cancel)),
        })
    }

    pub(crate) fn connection_snapshot(&self) -> ConnectionSnapshot {
        self.link.snapshot()
    }
    pub(crate) fn subscribe_connection(&self) -> tokio::sync::watch::Receiver<ConnectionSnapshot> {
        self.link.subscribe()
    }
    pub(crate) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.link.snapshot().link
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
            tokio::time::timeout(self.request_timeout, link.attach_exec(attach))
                .await
                .map_err(|_| {
                    DaemonClientError::RequestTimeout(anyhow::anyhow!(
                        "exec attach initialization timed out"
                    ))
                })?
                .map(Some)
        } else {
            Ok(None)
        }
    }
    pub async fn target_info(&self) -> Result<TargetInfoResponse, DaemonClientError> {
        self.rpc_link()?.cached_info().ok_or_else(|| {
            DaemonClientError::Transport(anyhow::anyhow!("daemon metadata is not initialized"))
        })
    }
    pub async fn exec_start(
        &self,
        req: &ExecStartRequest,
    ) -> Result<ExecControlResponse, DaemonClientError> {
        let link = self.rpc_link()?;
        if !link.supports_exec_stream() {
            return Err(DaemonClientError::Decode(anyhow::anyhow!(
                "daemon does not support exec output streams"
            )));
        }
        link.exec_start(req, self.request_timeout).await
    }

    pub async fn exec_write(
        &self,
        req: &ExecWriteRequest,
    ) -> Result<ExecControlResponse, DaemonClientError> {
        self.rpc_link()?.exec_write(req, self.request_timeout).await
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
}

fn log_connect_error(target: &str, error: &DaemonClientError, first: bool) {
    if error.is_connection_rejected() {
        tracing::error!(target, %error, "daemon candidate rejected; reconnect remains enabled");
    } else if first {
        tracing::warn!(target, %error, "daemon unavailable; reconnecting");
    } else {
        tracing::debug!(target, %error, "daemon reconnect failed");
    }
}

fn spawn_forward_reconnect(
    slot: DaemonLinkSlot,
    target_name: String,
    config: TargetConfig,
    broker_id: String,
    liveness: LivenessConfig,
    cancel: CancellationToken,
) {
    tokio::spawn(async move {
        let mut backoff = Duration::from_millis(200);
        loop {
            let work = async {
                if let Some(link) = slot.snapshot().link {
                    supervise_link(&slot, &link, &target_name, liveness).await;
                }
                tokio::time::sleep(jittered(backoff)).await;
                match crate::daemon_link::DaemonLink::connect(&target_name, &config, &broker_id)
                    .await
                {
                    Ok(link) => {
                        slot.install(Arc::new(link));
                        backoff = Duration::from_millis(200);
                        tracing::info!(target = %target_name, "daemon connection ready");
                    }
                    Err(error) => {
                        slot.unavailable();
                        log_connect_error(&target_name, &error, false);
                        backoff = (backoff * 2).min(Duration::from_secs(10));
                    }
                }
            };
            tokio::select! { _ = cancel.cancelled() => break, _ = work => {} }
        }
    });
}

async fn supervise_link(
    slot: &DaemonLinkSlot,
    link: &Arc<crate::daemon_link::DaemonLink>,
    target: &str,
    liveness: LivenessConfig,
) {
    let mut state = link.state();
    let mut installed = slot.subscribe();
    let mut interval = tokio::time::interval(liveness.interval());
    interval.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    interval.tick().await;
    let mut missed = 0;
    loop {
        if link.is_closed() {
            slot.clear(link);
            return;
        }
        tokio::select! {
            _ = link.rotation_requested() => {
                if !link.is_idle() { continue; }
                tracing::info!(target, "rotating idle daemon connection");
                slot.clear(link); return;
            }
            changed = installed.changed() => {
                if changed.is_err() || !slot.snapshot().link.as_ref().is_some_and(|current| Arc::ptr_eq(current, link)) { return; }
            }
            changed = state.changed() => {
                if changed.is_err() || link.is_closed() { slot.clear(link); return; }
            }
            _ = interval.tick() => {
                match link.ping_with_timeout(liveness.timeout()).await {
                    Ok(()) => { missed = 0; slot.update(link, CachedTargetHealthStatus::Healthy); }
                    Err(error) => {
                        missed += 1;
                        if missed >= liveness.missed_pongs {
                            tracing::warn!(target, missed, %error, "daemon missed pongs; reconnecting");
                            slot.clear(link); return;
                        }
                        slot.update(link, CachedTargetHealthStatus::MaybeUnhealthy);
                    }
                }
            }
        }
    }
}

fn spawn_reverse_link_supervisor(
    slot: DaemonLinkSlot,
    target_name: String,
    liveness: LivenessConfig,
    cancel: CancellationToken,
) {
    tokio::spawn(async move {
        let mut changes = slot.subscribe();
        loop {
            let work = async {
                if let Some(link) = slot.snapshot().link {
                    supervise_link(&slot, &link, &target_name, liveness).await;
                } else {
                    let _ = changes.changed().await;
                }
            };
            tokio::select! { _ = cancel.cancelled() => break, _ = work => {} }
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

#[cfg(test)]
mod tests {
    use super::*;
    use remote_exec_proto::generated::contract::MessageKind;

    #[tokio::test]
    async fn pongs_restore_health_and_missed_pongs_disconnect() {
        let (link, _handle, mut control) = crate::daemon_link::health_tests::idle_link().await;
        let slot = DaemonLinkSlot::default();
        slot.install(link.clone());
        let mut changes = slot.subscribe();
        let supervised_slot = slot.clone();
        let supervised_link = link.clone();
        let task = tokio::spawn(async move {
            supervise_link(
                &supervised_slot,
                &supervised_link,
                "test",
                LivenessConfig {
                    interval_ms: 30,
                    timeout_ms: 15,
                    missed_pongs: 2,
                },
            )
            .await;
        });
        let exercise = async {
            let _first = remote_exec_mux::read_frame(&mut control).await.unwrap();
            while changes.borrow_and_update().health
                != Some(CachedTargetHealthStatus::MaybeUnhealthy)
            {
                changes.changed().await.unwrap();
            }
            let (kind, body) = remote_exec_mux::read_frame(&mut control).await.unwrap();
            assert_eq!(kind, MessageKind::Ping);
            remote_exec_mux::write_frame(&mut control, MessageKind::Pong, &body)
                .await
                .unwrap();
            while changes.borrow_and_update().health != Some(CachedTargetHealthStatus::Healthy) {
                changes.changed().await.unwrap();
            }
            task.await.unwrap();
            assert!(slot.snapshot().link.is_none());
            assert_eq!(
                slot.snapshot().health,
                Some(CachedTargetHealthStatus::Unhealthy)
            );
        };
        tokio::time::timeout(Duration::from_secs(2), exercise)
            .await
            .expect("liveness must progress without health probes");
    }
}
