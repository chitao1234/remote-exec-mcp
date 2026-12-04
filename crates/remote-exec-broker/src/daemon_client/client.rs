use std::sync::Arc;
use std::time::Duration;

use remote_exec_proto::generated::messages::rpc;
use remote_exec_proto::rpc::{
    FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse, FileWriteRequest,
    FileWriteResponse, ImageReadRequest, PatchApplyRequest, PatchApplyResponse,
};
use remote_exec_util::reconnect_log::ReconnectLog;
use tokio_util::sync::CancellationToken;

use super::{ConnectionSnapshot, DaemonClientError, DaemonLinkSlot};
use crate::config::{LivenessConfig, TargetConfig};
use crate::port_forward::ForwardCleanupHandle;
use crate::reverse_transport::ReverseTargetConnection;
use crate::target::CachedTargetHealthStatus;

struct ConnectionLifetime {
    cancel: CancellationToken,
    slot: DaemonLinkSlot,
    _identity: super::TargetIdentityBinding,
    task: std::sync::Mutex<Option<tokio::task::JoinHandle<()>>>,
    cleanup: ForwardCleanupHandle,
    cleanup_task: std::sync::Mutex<Option<tokio::task::JoinHandle<()>>>,
}
impl Drop for ConnectionLifetime {
    fn drop(&mut self) {
        self.cancel.cancel();
        self._identity.cancel_candidate();
        self.slot.unavailable();
        self.cleanup.close();
        if let Some(task) = self
            .cleanup_task
            .get_mut()
            .unwrap_or_else(|p| p.into_inner())
            .take()
        {
            task.abort();
        }
    }
}

#[derive(Clone)]
pub struct DaemonClient {
    link: DaemonLinkSlot,
    reverse: bool,
    target_name: String,
    request_timeout: Duration,
    admission_timeout: Duration,
    _lifetime: Arc<ConnectionLifetime>,
}

impl DaemonClient {
    pub(crate) fn new(
        target_name: impl Into<String>,
        config: &TargetConfig,
        reverse_connection: Option<ReverseTargetConnection>,
        broker_id: &str,
        liveness: LivenessConfig,
        identity: super::TargetIdentityBinding,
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
        let task = if reverse {
            spawn_reverse_link_supervisor(
                slot.clone(),
                target_name.clone(),
                liveness,
                cancel.clone(),
            )
        } else {
            spawn_forward_reconnect(
                slot.clone(),
                target_name.clone(),
                config.clone(),
                broker_id.to_string(),
                liveness,
                cancel.clone(),
                identity.clone(),
            )
        };
        let (cleanup, cleanup_worker) = ForwardCleanupHandle::remote(slot.clone(), cancel.clone());
        let cleanup_task = tokio::spawn(cleanup_worker.run());
        Ok(Self {
            link: slot.clone(),
            reverse,
            target_name,
            request_timeout: config.timeouts.request_timeout(),
            admission_timeout: config
                .timeouts
                .connect_timeout()
                .saturating_add(config.timeouts.startup_probe_timeout())
                .saturating_mul(
                    u32::try_from(config.alternative_addresses.len().saturating_add(1))
                        .unwrap_or(u32::MAX),
                ),
            _lifetime: Arc::new(ConnectionLifetime {
                cancel,
                slot: slot.clone(),
                _identity: identity,
                task: std::sync::Mutex::new(Some(task)),
                cleanup,
                cleanup_task: std::sync::Mutex::new(Some(cleanup_task)),
            }),
        })
    }

    pub(crate) async fn shutdown(&self) {
        self._lifetime.cancel.cancel();
        self._lifetime.cleanup.close();
        let link = self.link.close_current();
        let task = self
            ._lifetime
            .task
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take();
        if let Some(task) = task {
            let _ = task.await;
        }
        let cleanup_task = self
            ._lifetime
            .cleanup_task
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take();
        if let Some(task) = cleanup_task {
            let _ = task.await;
        }
        self._lifetime._identity.join_candidate().await;
        if let Some(link) = link {
            link.wait_closed().await;
        }
    }

    pub(crate) fn forward_cleanup_handle(&self) -> ForwardCleanupHandle {
        self._lifetime.cleanup.clone()
    }

    pub(crate) fn request_timeout(&self) -> Duration {
        self.request_timeout
    }

    pub(crate) fn admission_timeout(&self) -> Duration {
        self.admission_timeout
    }

    /// Wait for the connection supervisor's verified link. A caller abandoning
    /// this wait does not cancel the shared connection attempt or replay work.
    pub(crate) async fn wait_link_until(
        &self,
        deadline: tokio::time::Instant,
    ) -> Result<Arc<crate::daemon_link::DaemonLink>, DaemonClientError> {
        let mut changes = self.link.subscribe();
        let timeout = || {
            DaemonClientError::RequestTimeout(anyhow::anyhow!(
                "waiting for daemon `{}` connection timed out",
                self.target_name
            ))
        };
        tokio::time::timeout_at(deadline, async {
            loop {
                if self._lifetime.cancel.is_cancelled() {
                    return Err(DaemonClientError::Transport(anyhow::anyhow!(
                        "daemon connection to `{}` is shutting down",
                        self.target_name
                    )));
                }
                if tokio::time::Instant::now() >= deadline {
                    return Err(timeout());
                }
                // Mark the snapshot observed before checking it so installation
                // between this check and changed() cannot lose its wakeup.
                let link = changes.borrow_and_update().link.clone();
                if let Some(link) = link.filter(|link| !link.is_closed()) {
                    return Ok(link);
                }
                tokio::select! {
                    biased;
                    _ = self._lifetime.cancel.cancelled() => {},
                    changed = changes.changed() => {
                        if changed.is_err() {
                            return Err(DaemonClientError::Transport(anyhow::anyhow!(
                                "daemon connection supervisor stopped"
                            )));
                        }
                    }
                }
            }
        })
        .await
        .map_err(|_| timeout())?
    }

    pub(crate) fn connection_snapshot(&self) -> ConnectionSnapshot {
        self.link.snapshot()
    }
    pub(crate) fn subscribe_connection(&self) -> tokio::sync::watch::Receiver<ConnectionSnapshot> {
        self.link.subscribe()
    }
    pub(crate) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.link.current_link()
    }
    pub(crate) fn rpc_link(
        &self,
    ) -> Result<Arc<crate::daemon_link::DaemonLink>, DaemonClientError> {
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
        mode: remote_exec_proto::wire_contract::TranscriptOpenMode,
        from_offset: u64,
        gaps_from_offset: u64,
    ) -> Result<
        Option<(
            remote_exec_mux::MuxStream,
            remote_exec_proto::wire_contract::TranscriptOpenResult,
        )>,
        DaemonClientError,
    > {
        let link = self.rpc_link()?;
        if link.supports_transcript_sink() {
            link.open_transcript_sink(public_session_id, mode, from_offset, gaps_from_offset)
                .await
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
    pub async fn patch_apply(
        &self,
        req: &PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        self.rpc_link()?
            .rpc_with_timeout::<rpc::PatchApply>(req, self.request_timeout)
            .await
    }

    pub async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<crate::image_data::ImageData, DaemonClientError> {
        self.rpc_link()?
            .image_read_with_timeout(
                req,
                tokio::time::Instant::now() + self.request_timeout,
                self.request_timeout,
            )
            .await
    }

    pub async fn file_read(
        &self,
        req: &FileReadRequest,
        max_response_bytes: u64,
    ) -> Result<FileReadResponse, DaemonClientError> {
        self.rpc_link()?
            .file_read_with_timeout(
                req,
                max_response_bytes,
                tokio::time::Instant::now() + self.request_timeout,
                self.request_timeout,
            )
            .await
    }

    pub async fn file_write(
        &self,
        req: &FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        self.rpc_link()?
            .file_write_with_timeout(
                req,
                tokio::time::Instant::now() + self.request_timeout,
                self.request_timeout,
            )
            .await
    }

    pub async fn file_edit(
        &self,
        req: &FileEditRequest,
    ) -> Result<FileEditResponse, DaemonClientError> {
        self.rpc_link()?
            .rpc_with_timeout::<rpc::FileEdit>(req, self.request_timeout)
            .await
    }
}

fn spawn_forward_reconnect(
    slot: DaemonLinkSlot,
    target_name: String,
    config: TargetConfig,
    broker_id: String,
    liveness: LivenessConfig,
    cancel: CancellationToken,
    identity: super::TargetIdentityBinding,
) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        let mut diagnostics = ReconnectLog::new(config.alternative_addresses.len() + 1);
        let mut backoff = Duration::from_millis(200);
        loop {
            let work = async {
                // The first attempt and every reconnect have the same owner.
                // Only retries sleep; construction and first use need no probe.
                let delay = match crate::daemon_link::DaemonLink::connect_bound(
                    &target_name,
                    &config,
                    &broker_id,
                    &identity,
                    &mut diagnostics,
                )
                .await
                {
                    Ok(link) => {
                        let link = Arc::new(link);
                        slot.install(link.clone());
                        backoff = Duration::from_millis(200);
                        supervise_link(&slot, &link, &target_name, liveness).await;
                        backoff
                    }
                    Err(error) => {
                        slot.unavailable();
                        tracing::debug!(target = %target_name, %error, "daemon reconnect failed");
                        let delay = backoff;
                        backoff = (backoff * 2).min(Duration::from_secs(10));
                        delay
                    }
                };
                tokio::time::sleep(jittered(delay)).await;
            };
            tokio::select! { biased; _ = cancel.cancelled() => break, _ = work => {} }
        }
        let link = slot.close_current();
        if let Some(link) = link {
            link.wait_closed().await;
        }
        identity.join_candidate().await;
    })
}

async fn supervise_link(
    slot: &DaemonLinkSlot,
    link: &Arc<crate::daemon_link::DaemonLink>,
    target: &str,
    liveness: LivenessConfig,
) {
    let mut installed = slot.subscribe();
    let mut state = link.state();
    let mut interval = tokio::time::interval(liveness.interval());
    interval.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    interval.tick().await;
    let mut missed = 0;
    let mut probe = None;
    loop {
        // Subscribe before checking identity. A replacement between an outer
        // snapshot and this subscription must not leave us supervising the old
        // connection until another unrelated slot change arrives.
        if !installed
            .borrow_and_update()
            .link
            .as_ref()
            .is_some_and(|current| Arc::ptr_eq(current, link))
        {
            return;
        }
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
            _ = interval.tick(), if probe.is_none() => {
                probe = Some(Box::pin(link.ping_with_timeout(liveness.timeout())));
            }
            result = async { probe.as_mut().unwrap().await }, if probe.is_some() => {
                probe = None;
                match result {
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
) -> tokio::task::JoinHandle<()> {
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
        let link = slot.close_current();
        if let Some(link) = link {
            link.wait_closed().await;
        }
    })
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

    fn connecting_client(addr: std::net::SocketAddr) -> DaemonClient {
        let config: TargetConfig = serde_json::from_value(serde_json::json!({
            "base_url": format!("http://{addr}"),
            "allow_insecure_http": true,
            "timeouts": {"connect_ms": 30000, "startup_probe_ms": 30000}
        }))
        .unwrap();
        DaemonClient::new(
            "pending",
            &config,
            None,
            "broker",
            LivenessConfig::default(),
            super::super::DaemonIdentityDirectory::default().target("pending"),
        )
        .unwrap()
    }

    #[tokio::test]
    async fn construction_returns_before_the_background_handshake_completes() {
        use tokio::io::AsyncReadExt;
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let client = connecting_client(listener.local_addr().unwrap());
        assert!(client.daemon_link().is_none());
        assert_eq!(client.admission_timeout(), Duration::from_secs(60));
        let (mut peer, _) = tokio::time::timeout(Duration::from_secs(1), listener.accept())
            .await
            .expect("the supervisor must start connecting in the background")
            .unwrap();
        let mut header = [0u8; 12];
        peer.read_exact(&mut header).await.unwrap();
        tokio::time::timeout(Duration::from_secs(1), client.shutdown())
            .await
            .expect("shutdown must cancel and join a pending first handshake");
        let mut remaining = Vec::new();
        tokio::time::timeout(Duration::from_secs(1), peer.read_to_end(&mut remaining))
            .await
            .expect("candidate transport must close when its supervisor stops")
            .unwrap();
    }

    #[tokio::test]
    async fn timed_out_and_cancelled_waiters_do_not_cancel_the_shared_candidate() {
        use tokio::io::AsyncReadExt;
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let client = connecting_client(listener.local_addr().unwrap());
        let (mut peer, _) = listener.accept().await.unwrap();
        let mut header = [0u8; 12];
        peer.read_exact(&mut header).await.unwrap();
        let result = client
            .wait_link_until(tokio::time::Instant::now() + Duration::from_millis(10))
            .await;
        assert!(matches!(result, Err(DaemonClientError::RequestTimeout(_))));
        let waiting = client.clone();
        let waiter = tokio::spawn(async move {
            waiting
                .wait_link_until(tokio::time::Instant::now() + Duration::from_secs(30))
                .await
        });
        tokio::task::yield_now().await;
        waiter.abort();
        assert!(matches!(waiter.await, Err(error) if error.is_cancelled()));
        let mut bytes = [0u8; 1024];
        loop {
            match tokio::time::timeout(Duration::from_millis(10), peer.read(&mut bytes)).await {
                Err(_) => break,
                Ok(Ok(0)) => panic!("an abandoned caller must not close the shared candidate"),
                Ok(Ok(_)) => {}
                Ok(Err(error)) => panic!("candidate transport failed: {error}"),
            }
        }
        let (link, _handle, _inbound, _gate) = crate::daemon_link::health_tests::peer_link().await;
        client.link.install(link.clone());
        let received = client
            .wait_link_until(tokio::time::Instant::now() + Duration::from_secs(1))
            .await
            .unwrap();
        assert!(Arc::ptr_eq(&received, &link));
        client.shutdown().await;
    }

    #[tokio::test]
    async fn shutdown_wakes_a_waiter_before_its_connection_deadline() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let client = connecting_client(listener.local_addr().unwrap());
        let (_peer, _) = listener.accept().await.unwrap();
        let waiting = client.clone();
        let waiter = tokio::spawn(async move {
            waiting
                .wait_link_until(tokio::time::Instant::now() + Duration::from_secs(30))
                .await
        });
        tokio::task::yield_now().await;
        client.shutdown().await;
        let result = tokio::time::timeout(Duration::from_secs(1), waiter)
            .await
            .expect("shutdown must wake connection admission")
            .unwrap();
        assert!(matches!(result, Err(DaemonClientError::Transport(_))));
        assert!(client.daemon_link().is_none());
    }

    #[tokio::test]
    async fn slot_shares_metadata_and_retains_it_when_the_connection_closes() {
        let (link, _handle, _inbound, _gate) = crate::daemon_link::health_tests::peer_link().await;
        let info = link.cached_info();
        let slot = DaemonLinkSlot::default();
        slot.install(link.clone());
        let snapshot = slot.snapshot();
        assert!(Arc::ptr_eq(snapshot.last_info.as_ref().unwrap(), &info));
        assert!(Arc::ptr_eq(&slot.current_link().unwrap(), &link));
        slot.clear(&link);
        let offline = slot.snapshot();
        assert!(offline.link.is_none());
        assert!(slot.current_link().is_none());
        assert!(Arc::ptr_eq(offline.last_info.as_ref().unwrap(), &info));
    }

    #[tokio::test]
    async fn resolved_operation_does_not_follow_a_replaced_connection() {
        let (old, _old_handle, _old_inbound, _old_gate) =
            crate::daemon_link::health_tests::peer_link().await;
        let (new, _new_handle, mut new_inbound, _new_gate) =
            crate::daemon_link::health_tests::peer_link().await;
        let slot = DaemonLinkSlot::default();
        slot.install(old.clone());
        let cancel = CancellationToken::new();
        let (cleanup, _worker) = ForwardCleanupHandle::remote(slot.clone(), cancel.clone());
        let client = DaemonClient {
            link: slot.clone(),
            reverse: true,
            target_name: "test".into(),
            request_timeout: Duration::from_secs(1),
            admission_timeout: Duration::from_secs(1),
            _lifetime: Arc::new(ConnectionLifetime {
                cancel,
                slot: slot.clone(),
                _identity: super::super::DaemonIdentityDirectory::default().target("test"),
                task: std::sync::Mutex::new(None),
                cleanup,
                cleanup_task: std::sync::Mutex::new(None),
            }),
        };
        let target =
            crate::TargetHandle::unavailable(crate::target::TargetBackend::remote(client), None);
        let resolved = target.resolve_ready().await.unwrap();
        assert!(Arc::ptr_eq(&resolved.link(), &old));
        assert!(std::ptr::eq(resolved.info(), old.cached_info().as_ref()));
        slot.install(new.clone());
        assert!(old.is_closed());
        let request = remote_exec_proto::rpc::FileReadRequest {
            path: "unused".into(),
            offset: None,
            limit: 1,
        };
        assert!(resolved.file_read(&request, 1024).await.is_err());
        assert!(Arc::ptr_eq(
            &target.resolve_ready().await.unwrap().link(),
            &new
        ));
        assert!(
            tokio::time::timeout(Duration::from_millis(30), new_inbound.recv())
                .await
                .is_err(),
            "the old operation must not open an RPC stream on the replacement"
        );
    }

    #[tokio::test]
    async fn supervision_of_an_already_replaced_snapshot_returns_without_another_notification() {
        let (old, _old_handle, _old_inbound, _old_gate) =
            crate::daemon_link::health_tests::peer_link().await;
        let (new, _new_handle, _new_inbound, _new_gate) =
            crate::daemon_link::health_tests::peer_link().await;
        let slot = DaemonLinkSlot::default();
        slot.install(old.clone());
        slot.install(new.clone());
        assert!(old.is_closed(), "replacement must close a retained old Arc");
        slot.install(new.clone());
        assert!(
            !new.is_closed(),
            "reinstalling the same Arc must not close it"
        );
        tokio::time::timeout(
            Duration::from_millis(200),
            supervise_link(&slot, &old, "test", LivenessConfig::default()),
        )
        .await
        .expect("a stale snapshot cannot wait for a future slot change");
        assert!(Arc::ptr_eq(&slot.snapshot().link.unwrap(), &new));
    }

    #[tokio::test]
    async fn rotation_does_not_wait_for_a_pending_ping_timeout() {
        let (link, _handle, _inbound, gate) = crate::daemon_link::health_tests::peer_link().await;
        // Complete a probe first so the initial RTT exchange cannot satisfy the
        // held-Pong barrier for the supervisor's subsequent explicit probe.
        link.ping().await.unwrap();
        gate.hold_pongs();
        let slot = DaemonLinkSlot::default();
        slot.install(link.clone());
        let owned_slot = slot.clone();
        let owned_link = link.clone();
        let task = tokio::spawn(async move {
            supervise_link(
                &owned_slot,
                &owned_link,
                "test",
                LivenessConfig {
                    interval_ms: 1,
                    timeout_ms: 60_000,
                    missed_pongs: 2,
                },
            )
            .await;
        });
        tokio::time::timeout(Duration::from_secs(3), gate.wait_for_held_pong())
            .await
            .expect("the peer must receive a probe while its reply is held");
        assert!(!task.is_finished());
        link.request_rotation();
        tokio::time::timeout(Duration::from_secs(3), task)
            .await
            .expect("rotation must be observed while a probe is pending")
            .unwrap();
        assert!(link.is_closed());
        assert!(slot.snapshot().link.is_none());
    }

    #[tokio::test]
    async fn pongs_restore_health_and_missed_pongs_disconnect() {
        let (link, _handle, _inbound, gate) = crate::daemon_link::health_tests::peer_link().await;
        gate.set(true);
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
            while changes.borrow_and_update().health
                != Some(CachedTargetHealthStatus::MaybeUnhealthy)
            {
                changes.changed().await.unwrap();
            }
            gate.set(false);
            while changes.borrow_and_update().health != Some(CachedTargetHealthStatus::Healthy) {
                changes.changed().await.unwrap();
            }
            gate.set(true);
            task.await.unwrap();
            assert!(
                link.is_closed(),
                "a retained old link must be closed to trigger reverse reconnect"
            );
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
