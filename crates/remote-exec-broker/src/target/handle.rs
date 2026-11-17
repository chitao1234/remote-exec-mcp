use std::sync::Arc;
use std::time::Duration;

use remote_exec_proto::rpc::{
    ExecStartRequest, FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse,
    FileWriteRequest, FileWriteResponse, ImageReadRequest, ImageReadResponse, PatchApplyRequest,
    PatchApplyResponse, TargetInfoResponse,
};

use crate::daemon_client::DaemonClientError;

use super::TargetBackend;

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
    pub(crate) fn backend(&self) -> TargetBackend {
        self.backend.clone()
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
    pub(crate) async fn cached_daemon_info(&self) -> Option<Arc<TargetInfoResponse>> {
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
    /// Resolve one operation against the exact connection whose metadata it
    /// checks. Reconnection may close it, but cannot redirect this operation.
    pub(crate) fn resolve(&self) -> anyhow::Result<VerifiedTarget<'_>> {
        let link = if let Some(client) = self.backend.remote_client() {
            client.rpc_link().map_err(DaemonClientError::into_anyhow)?
        } else {
            self.backend
                .daemon_link()
                .ok_or_else(|| anyhow::anyhow!("embedded daemon mux connection is unavailable"))?
        };
        Ok(VerifiedTarget { handle: self, link })
    }

    pub(crate) fn rotate_connection_if_idle(&self, min_age: Duration) -> bool {
        self.backend.rotate_connection_if_idle(min_age)
    }

    pub(crate) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.backend.daemon_link()
    }
}

/// A request-local view, never retained in the target registry. It ties all
/// capability checks to the actual remote connection used by that request.
pub(crate) struct VerifiedTarget<'a> {
    handle: &'a TargetHandle,
    link: Arc<crate::daemon_link::DaemonLink>,
}

impl<'a> VerifiedTarget<'a> {
    pub(crate) fn info(&self) -> &TargetInfoResponse {
        // Embedded metadata includes the broker's effective local limits.
        self.handle
            .local_info
            .as_deref()
            .unwrap_or_else(|| self.link.info())
    }
    pub(crate) fn handle(&self) -> &'a TargetHandle {
        self.handle
    }
    pub(crate) fn backend(&self) -> TargetBackend {
        self.handle.backend()
    }
    pub(crate) fn link(&self) -> Arc<crate::daemon_link::DaemonLink> {
        self.link.clone()
    }
    pub(crate) fn request_timeout(&self) -> Duration {
        self.handle.backend.remote_client().map_or_else(
            || Duration::from_millis(remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS),
            crate::daemon_client::DaemonClient::request_timeout,
        )
    }
    pub(crate) async fn start_exec(
        &self,
        req: &ExecStartRequest,
    ) -> Result<crate::daemon_link::PendingExecStart, DaemonClientError> {
        self.link.start_exec(req, self.request_timeout()).await
    }
    pub(crate) async fn patch_apply(
        &self,
        req: &PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.patch_apply(req).await
        } else {
            self.link
                .rpc_with_timeout(
                    remote_exec_mux::RpcOperation::PatchApply,
                    req,
                    self.request_timeout(),
                )
                .await
        }
    }
    pub(crate) async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<ImageReadResponse, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.image_read(req).await
        } else {
            self.link
                .rpc_with_timeout(
                    remote_exec_mux::RpcOperation::ImageRead,
                    req,
                    self.request_timeout(),
                )
                .await
        }
    }
    pub(crate) async fn file_read(
        &self,
        req: &FileReadRequest,
    ) -> Result<FileReadResponse, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.file_read(req).await
        } else {
            self.link
                .rpc_with_timeout(
                    remote_exec_mux::RpcOperation::FileRead,
                    req,
                    self.request_timeout(),
                )
                .await
        }
    }
    pub(crate) async fn file_write(
        &self,
        req: &FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.file_write(req).await
        } else {
            self.link
                .rpc_with_timeout(
                    remote_exec_mux::RpcOperation::FileWrite,
                    req,
                    self.request_timeout(),
                )
                .await
        }
    }
    pub(crate) async fn file_edit(
        &self,
        req: &FileEditRequest,
    ) -> Result<FileEditResponse, DaemonClientError> {
        if self.handle.local_info.is_some() {
            self.handle.backend.file_edit(req).await
        } else {
            self.link
                .rpc_with_timeout(
                    remote_exec_mux::RpcOperation::FileEdit,
                    req,
                    self.request_timeout(),
                )
                .await
        }
    }
}
