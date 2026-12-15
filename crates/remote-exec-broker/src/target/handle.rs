use std::sync::Arc;
use std::time::Duration;

use remote_exec_proto::rpc::{
    ExecStartRequest, FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse,
    FileWriteRequest, FileWriteResponse, ImageReadRequest, PatchApplyRequest, PatchApplyResponse,
    TargetInfoResponse,
};

use crate::daemon_client::{DaemonClientError, DaemonInstance};

use super::{InstanceConnection, TargetBackend};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum CachedTargetHealthStatus {
    Healthy,
    MaybeUnhealthy,
    Unhealthy,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub(crate) struct CachedTargetStatus {
    pub(crate) healthy: bool,
    pub(crate) health_status: Option<CachedTargetHealthStatus>,
    pub(crate) daemon_info: Option<Arc<TargetInfoResponse>>,
}

#[derive(Clone)]
pub struct TargetHandle {
    pub(super) backend: TargetBackend,
    local_info: Option<Arc<TargetInfoResponse>>,
    expected_daemon_id: Option<String>,
}
impl TargetHandle {
    pub(crate) fn dynamic_reverse(&self) -> Option<crate::config::ReverseTransport> {
        self.backend.remote_client()?.identity().dynamic_reverse()
    }

    pub(crate) fn expected_daemon_id(&self) -> Option<&str> {
        self.expected_daemon_id.as_deref()
    }

    pub(crate) fn backend(&self) -> TargetBackend {
        self.backend.clone()
    }

    pub(crate) fn request_reconnect(&self) -> Option<bool> {
        self.backend
            .remote_client()
            .map(crate::daemon_client::DaemonClient::request_reconnect)
    }

    pub(crate) fn admin_connection_snapshot(
        &self,
    ) -> (
        bool,
        Option<CachedTargetHealthStatus>,
        Option<Arc<TargetInfoResponse>>,
        Option<u64>,
    ) {
        if let Some(client) = self.backend.remote_client() {
            let snapshot = client.connection_snapshot();
            let connected = snapshot.link.as_ref().is_some_and(|link| !link.is_closed());
            return (
                connected,
                snapshot.health,
                snapshot.last_info,
                snapshot.disconnected_at.map(|at| at.elapsed().as_secs()),
            );
        }
        (
            self.local_info.is_some(),
            self.local_info
                .as_ref()
                .map(|_| CachedTargetHealthStatus::Healthy),
            self.local_info.clone(),
            None,
        )
    }
    pub(crate) fn verified(
        backend: TargetBackend,
        expected_daemon_id: Option<String>,
        info: &TargetInfoResponse,
    ) -> Self {
        Self {
            backend,
            local_info: Some(Arc::new(info.clone())),
            expected_daemon_id,
        }
    }
    pub(crate) fn unavailable(backend: TargetBackend, expected_daemon_id: Option<String>) -> Self {
        Self {
            backend,
            local_info: None,
            expected_daemon_id,
        }
    }
    /// An unverified endpoint can still resolve this principal. A missing cache
    /// alone cannot establish that a persisted source was removed.
    pub(crate) fn could_resolve_daemon(&self, daemon_id: &str) -> bool {
        self.expected_daemon_id
            .as_deref()
            .is_none_or(|expected| expected == daemon_id)
    }
    pub(crate) fn cached_daemon_info(&self) -> Option<Arc<TargetInfoResponse>> {
        if let Some(client) = self.backend.remote_client() {
            return client.connection_snapshot().last_info;
        }
        self.local_info.clone()
    }
    pub(crate) async fn cached_status(&self) -> CachedTargetStatus {
        if let Some(client) = self.backend.remote_client() {
            let snapshot = client.connection_snapshot();
            let info = snapshot.link.map(|link| link.cached_info());
            return CachedTargetStatus {
                healthy: info.is_some(),
                health_status: snapshot.health,
                daemon_info: info,
            };
        }
        CachedTargetStatus {
            healthy: self.local_info.is_some(),
            health_status: self
                .local_info
                .as_ref()
                .map(|_| CachedTargetHealthStatus::Healthy),
            daemon_info: self.local_info.clone(),
        }
    }
    pub(crate) fn request_timeout(&self) -> Duration {
        self.backend.remote_client().map_or_else(
            || Duration::from_millis(remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS),
            crate::daemon_client::DaemonClient::request_timeout,
        )
    }

    pub(crate) fn request_deadline(&self) -> tokio::time::Instant {
        tokio::time::Instant::now() + self.request_timeout()
    }

    pub(crate) fn admission_budget(&self) -> Duration {
        self.backend.remote_client().map_or_else(
            || self.request_timeout(),
            |client| client.admission_timeout().min(self.request_timeout()),
        )
    }

    pub(crate) fn instance_connection(&self, instance: &DaemonInstance) -> InstanceConnection {
        let (info, link) = if let Some(client) = self.backend.remote_client() {
            let snapshot = client.connection_snapshot();
            (snapshot.last_info, snapshot.link)
        } else {
            (self.local_info.clone(), self.daemon_link())
        };
        match info.as_deref() {
            Some(info) if instance.matches(info) => match link {
                Some(link) => InstanceConnection::Connected(link, self.request_timeout()),
                None => InstanceConnection::Unavailable,
            },
            Some(info) if info.daemon_id == instance.daemon_id => InstanceConnection::Restarted,
            Some(_) => InstanceConnection::Rebound,
            None => InstanceConnection::Unavailable,
        }
    }

    pub(crate) async fn resolve_ready(&self) -> anyhow::Result<VerifiedTarget> {
        self.resolve_until(self.request_deadline()).await
    }

    /// Resolve against the exact connection whose metadata the request checks.
    /// Waiting consumes the operation's existing RPC budget. Reconnection may
    /// close the chosen link, but cannot redirect or replay dispatched work.
    /// The supervisor continues independently if this particular caller leaves.
    pub(crate) async fn resolve_until(
        &self,
        deadline: tokio::time::Instant,
    ) -> anyhow::Result<VerifiedTarget> {
        let link = if let Some(client) = self.backend.remote_client() {
            let admission =
                (tokio::time::Instant::now() + client.admission_timeout()).min(deadline);
            client
                .wait_link_until(admission)
                .await
                .map_err(DaemonClientError::into_anyhow)?
        } else {
            self.backend
                .daemon_link()
                .ok_or_else(|| anyhow::anyhow!("embedded daemon mux connection is unavailable"))?
        };
        Ok(VerifiedTarget {
            handle: self.clone(),
            link,
            deadline,
        })
    }

    pub(crate) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.backend.daemon_link()
    }
}

/// A request-local view, never retained in the target registry. It ties all
/// capability checks to the actual remote connection used by that request.
pub(crate) struct VerifiedTarget {
    handle: TargetHandle,
    link: Arc<crate::daemon_link::DaemonLink>,
    deadline: tokio::time::Instant,
}

impl VerifiedTarget {
    pub(crate) fn info(&self) -> &TargetInfoResponse {
        // Embedded metadata includes the broker's effective local limits.
        self.handle
            .local_info
            .as_deref()
            .unwrap_or_else(|| self.link.info())
    }
    pub(crate) fn handle(&self) -> &TargetHandle {
        &self.handle
    }
    pub(crate) fn backend(&self) -> TargetBackend {
        self.handle.backend()
    }
    pub(crate) fn link(&self) -> Arc<crate::daemon_link::DaemonLink> {
        self.link.clone()
    }
    pub(crate) fn request_timeout(&self) -> Duration {
        self.deadline
            .saturating_duration_since(tokio::time::Instant::now())
    }
    pub(crate) fn deadline(&self) -> tokio::time::Instant {
        self.deadline
    }
    pub(crate) async fn start_exec(
        &self,
        req: ExecStartRequest,
    ) -> Result<crate::daemon_link::PendingExecStart, DaemonClientError> {
        self.link.start_exec(req, self.request_timeout()).await
    }
    pub(crate) async fn patch_apply(
        &self,
        req: PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.patch_apply(req).await
        } else {
            self.link
                .rpc_with_timeout::<remote_exec_proto::generated::messages::rpc::PatchApply>(
                    &req,
                    self.request_timeout(),
                )
                .await
        }
    }
    pub(crate) async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<crate::image_data::ImageData, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.image_read(req).await
        } else {
            self.link
                .image_read_with_timeout(req, self.deadline, self.handle.request_timeout())
                .await
        }
    }
    pub(crate) async fn file_read(
        &self,
        req: &FileReadRequest,
        max_response_bytes: u64,
    ) -> Result<FileReadResponse, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.file_read(req, max_response_bytes).await
        } else {
            self.link
                .file_read_with_timeout(
                    req,
                    max_response_bytes,
                    self.deadline,
                    self.handle.request_timeout(),
                )
                .await
        }
    }
    pub(crate) async fn file_write(
        &self,
        req: FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.file_write(req).await
        } else {
            self.link
                .file_write_with_timeout(&req, self.deadline, self.handle.request_timeout())
                .await
        }
    }
    pub(crate) async fn file_edit(
        &self,
        req: FileEditRequest,
    ) -> Result<FileEditResponse, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.file_edit(req).await
        } else {
            self.link
                .rpc_with_timeout::<remote_exec_proto::generated::messages::rpc::FileEdit>(
                    &req,
                    self.request_timeout(),
                )
                .await
        }
    }
}
