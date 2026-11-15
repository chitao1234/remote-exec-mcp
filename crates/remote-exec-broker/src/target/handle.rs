use std::sync::Arc;
use std::time::Duration;

use remote_exec_proto::rpc::{
    DaemonIdentity, ExecControlResponse, ExecStartRequest, ExecWriteRequest, FileEditRequest,
    FileEditResponse, FileReadRequest, FileReadResponse, FileWriteRequest, FileWriteResponse,
    ImageReadRequest, ImageReadResponse, PatchApplyRequest, PatchApplyResponse, TargetCapabilities,
    TargetInfoResponse,
};

use crate::daemon_client::DaemonClientError;

use super::TargetBackend;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CachedDaemonInfo {
    pub exec_yield_policy: remote_exec_proto::wire_contract::ExecYieldPolicy,
    pub target: String,
    pub daemon_id: String,
    pub daemon_instance_id: String,
    pub identity: DaemonIdentity,
    pub capabilities: TargetCapabilities,
    pub supports_transfer_compression: bool,
    pub supports_image_read: bool,
}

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
    pub(crate) daemon_info: Option<CachedDaemonInfo>,
}

#[derive(Clone)]
pub struct TargetHandle {
    pub(super) backend: TargetBackend,
    local_info: Option<CachedDaemonInfo>,
}
#[derive(Clone, Copy)]
pub(crate) struct RemoteTargetHandle<'a> {
    handle: &'a TargetHandle,
}
impl TargetHandle {
    pub(crate) fn backend(&self) -> TargetBackend {
        self.backend.clone()
    }
    pub(crate) fn verified(
        backend: TargetBackend,
        _expected_name: Option<String>,
        _expected_id: Option<String>,
        info: &TargetInfoResponse,
    ) -> Self {
        Self {
            backend,
            local_info: Some(Self::cache_from_target_info(info)),
        }
    }
    pub(crate) fn unavailable(
        backend: TargetBackend,
        _expected_name: Option<String>,
        _expected_id: Option<String>,
    ) -> Self {
        Self {
            backend,
            local_info: None,
        }
    }
    pub(crate) async fn cached_daemon_info(&self) -> Option<CachedDaemonInfo> {
        if let Some(client) = self.backend.remote_client() {
            return client
                .connection_snapshot()
                .last_info
                .as_ref()
                .map(Self::cache_from_target_info);
        }
        self.local_info.clone()
    }
    pub(crate) async fn cached_status(&self) -> CachedTargetStatus {
        if let Some(client) = self.backend.remote_client() {
            let snapshot = client.connection_snapshot();
            let info = snapshot
                .link
                .and_then(|link| link.cached_info())
                .as_ref()
                .map(Self::cache_from_target_info);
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
    pub(crate) async fn ensure_daemon_info_cached(&self, _name: &str) -> anyhow::Result<()> {
        if self.backend.remote_client().is_some() {
            self.backend
                .target_info()
                .await
                .map_err(DaemonClientError::into_anyhow)?;
        }
        Ok(())
    }
    pub(crate) async fn cached_daemon_info_after_verification(
        &self,
        _name: &str,
    ) -> anyhow::Result<CachedDaemonInfo> {
        if let Some(info) = &self.local_info {
            return Ok(info.clone());
        }
        let info = self
            .backend
            .target_info()
            .await
            .map_err(DaemonClientError::into_anyhow)?;
        Ok(Self::cache_from_target_info(&info))
    }

    fn cache_from_target_info(info: &TargetInfoResponse) -> CachedDaemonInfo {
        CachedDaemonInfo {
            exec_yield_policy: info.exec_yield_policy,
            target: info.target.clone(),
            daemon_id: info.daemon_id.clone(),
            daemon_instance_id: info.daemon_instance_id.clone(),
            identity: info.identity.clone(),
            capabilities: info.capabilities.clone(),
            supports_transfer_compression: info.supports_transfer_compression,
            supports_image_read: info.supports_image_read,
        }
    }

    pub(crate) async fn exec_start(
        &self,
        req: &ExecStartRequest,
    ) -> Result<ExecControlResponse, DaemonClientError> {
        self.backend.exec_start(req).await
    }

    pub(crate) async fn exec_write(
        &self,
        req: &ExecWriteRequest,
    ) -> Result<ExecControlResponse, DaemonClientError> {
        self.backend.exec_write(req).await
    }

    pub(crate) async fn exec_terminate(
        &self,
        req: &remote_exec_proto::wire_contract::ExecTerminateRequest,
    ) -> Result<remote_exec_proto::wire_contract::ExecTerminateResponse, DaemonClientError> {
        self.backend.exec_terminate(req).await
    }

    pub(crate) async fn attach_exec(
        &self,
        attach: &remote_exec_proto::wire_contract::ExecAttach,
    ) -> Result<Option<crate::exec_stream::ExecStream>, DaemonClientError> {
        self.backend.attach_exec(attach).await
    }

    pub(crate) fn rotate_connection_if_idle(&self, min_age: Duration) -> bool {
        self.backend.rotate_connection_if_idle(min_age)
    }

    pub(crate) async fn patch_apply(
        &self,
        req: &PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        self.backend.patch_apply(req).await
    }

    pub(crate) async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<ImageReadResponse, DaemonClientError> {
        self.backend.image_read(req).await
    }

    pub(crate) async fn file_read(
        &self,
        req: &FileReadRequest,
    ) -> Result<FileReadResponse, DaemonClientError> {
        self.backend.file_read(req).await
    }

    pub(crate) async fn file_write(
        &self,
        req: &FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        self.backend.file_write(req).await
    }

    pub(crate) async fn file_edit(
        &self,
        req: &FileEditRequest,
    ) -> Result<FileEditResponse, DaemonClientError> {
        self.backend.file_edit(req).await
    }

    pub(crate) fn as_remote(&self) -> Option<RemoteTargetHandle<'_>> {
        self.backend
            .remote_client()
            .map(|_| RemoteTargetHandle { handle: self })
    }

    pub(crate) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.backend.daemon_link()
    }
}

impl RemoteTargetHandle<'_> {
    pub(crate) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.handle.daemon_link()
    }
}
