use std::sync::Arc;

use futures_util::future::BoxFuture;
use remote_exec_proto::rpc::{
    FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse, FileWriteRequest,
    FileWriteResponse, ImageReadRequest, PatchApplyRequest, PatchApplyResponse,
};

use crate::daemon_client::{DaemonClient, DaemonClientError};
use crate::local::backend::LocalDaemonClient;
use crate::port_forward::ForwardCleanupHandle;

#[derive(Clone)]
pub(crate) struct TargetBackend {
    client: Arc<dyn TargetBackendClient>,
}

trait TargetBackendClient: Send + Sync {
    fn forward_cleanup_handle(&self) -> ForwardCleanupHandle;
    fn shutdown(&self) -> BoxFuture<'_, ()>;

    fn open_transcript_sink<'a>(
        &'a self,
        public_session_id: &'a str,
        mode: remote_exec_proto::wire_contract::TranscriptOpenMode,
        from_offset: u64,
        gaps_from_offset: u64,
    ) -> BoxFuture<
        'a,
        Result<
            Option<(
                remote_exec_mux::MuxStream,
                remote_exec_proto::wire_contract::TranscriptOpenResult,
            )>,
            DaemonClientError,
        >,
    > {
        let _ = (public_session_id, mode, from_offset, gaps_from_offset);
        Box::pin(async { Ok(None) })
    }

    fn patch_apply(
        &self,
        req: PatchApplyRequest,
    ) -> BoxFuture<'_, Result<PatchApplyResponse, DaemonClientError>>;

    fn image_read<'a>(
        &'a self,
        req: &'a ImageReadRequest,
    ) -> BoxFuture<'a, Result<crate::image_data::ImageData, DaemonClientError>>;

    fn file_read<'a>(
        &'a self,
        req: &'a FileReadRequest,
        max_response_bytes: u64,
    ) -> BoxFuture<'a, Result<FileReadResponse, DaemonClientError>>;

    fn file_write(
        &self,
        req: FileWriteRequest,
    ) -> BoxFuture<'_, Result<FileWriteResponse, DaemonClientError>>;

    fn file_edit(
        &self,
        req: FileEditRequest,
    ) -> BoxFuture<'_, Result<FileEditResponse, DaemonClientError>>;

    fn remote_client(&self) -> Option<&DaemonClient> {
        None
    }

    fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        None
    }
}

impl TargetBackend {
    pub(crate) fn forward_cleanup_handle(&self) -> ForwardCleanupHandle {
        self.client.forward_cleanup_handle()
    }

    pub(crate) async fn shutdown(&self) {
        self.client.shutdown().await;
    }

    pub(crate) fn remote(client: DaemonClient) -> Self {
        Self::new(client)
    }

    pub(crate) fn local(client: LocalDaemonClient) -> Self {
        Self::new(client)
    }

    fn new(client: impl TargetBackendClient + 'static) -> Self {
        Self {
            client: Arc::new(client),
        }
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
        self.client
            .open_transcript_sink(public_session_id, mode, from_offset, gaps_from_offset)
            .await
    }

    pub(crate) fn rotate_connection_if_idle(&self, min_age: std::time::Duration) -> bool {
        self.client
            .remote_client()
            .is_some_and(|client| client.rotate_connection_if_idle(min_age))
    }

    pub(crate) async fn patch_apply(
        &self,
        req: PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        self.client.patch_apply(req).await
    }

    pub(crate) async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<crate::image_data::ImageData, DaemonClientError> {
        self.client.image_read(req).await
    }

    pub(crate) async fn file_read(
        &self,
        req: &FileReadRequest,
        max_response_bytes: u64,
    ) -> Result<FileReadResponse, DaemonClientError> {
        self.client.file_read(req, max_response_bytes).await
    }

    pub(crate) async fn file_write(
        &self,
        req: FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        self.client.file_write(req).await
    }

    pub(crate) async fn file_edit(
        &self,
        req: FileEditRequest,
    ) -> Result<FileEditResponse, DaemonClientError> {
        self.client.file_edit(req).await
    }

    pub(crate) fn remote_client(&self) -> Option<&DaemonClient> {
        self.client.remote_client()
    }

    pub(crate) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.client.daemon_link()
    }
}

impl TargetBackendClient for DaemonClient {
    fn forward_cleanup_handle(&self) -> ForwardCleanupHandle {
        DaemonClient::forward_cleanup_handle(self)
    }

    fn shutdown(&self) -> BoxFuture<'_, ()> {
        Box::pin(DaemonClient::shutdown(self))
    }

    fn open_transcript_sink<'a>(
        &'a self,
        public_session_id: &'a str,
        mode: remote_exec_proto::wire_contract::TranscriptOpenMode,
        from_offset: u64,
        gaps_from_offset: u64,
    ) -> BoxFuture<
        'a,
        Result<
            Option<(
                remote_exec_mux::MuxStream,
                remote_exec_proto::wire_contract::TranscriptOpenResult,
            )>,
            DaemonClientError,
        >,
    > {
        Box::pin(DaemonClient::open_transcript_sink(
            self,
            public_session_id,
            mode,
            from_offset,
            gaps_from_offset,
        ))
    }

    fn patch_apply(
        &self,
        req: PatchApplyRequest,
    ) -> BoxFuture<'_, Result<PatchApplyResponse, DaemonClientError>> {
        Box::pin(async move { DaemonClient::patch_apply(self, &req).await })
    }

    fn image_read<'a>(
        &'a self,
        req: &'a ImageReadRequest,
    ) -> BoxFuture<'a, Result<crate::image_data::ImageData, DaemonClientError>> {
        Box::pin(DaemonClient::image_read(self, req))
    }

    fn file_read<'a>(
        &'a self,
        req: &'a FileReadRequest,
        max_response_bytes: u64,
    ) -> BoxFuture<'a, Result<FileReadResponse, DaemonClientError>> {
        Box::pin(DaemonClient::file_read(self, req, max_response_bytes))
    }

    fn file_write(
        &self,
        req: FileWriteRequest,
    ) -> BoxFuture<'_, Result<FileWriteResponse, DaemonClientError>> {
        Box::pin(async move { DaemonClient::file_write(self, &req).await })
    }

    fn file_edit(
        &self,
        req: FileEditRequest,
    ) -> BoxFuture<'_, Result<FileEditResponse, DaemonClientError>> {
        Box::pin(async move { DaemonClient::file_edit(self, &req).await })
    }

    fn remote_client(&self) -> Option<&DaemonClient> {
        Some(self)
    }

    fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        DaemonClient::daemon_link(self)
    }
}

impl TargetBackendClient for LocalDaemonClient {
    fn forward_cleanup_handle(&self) -> ForwardCleanupHandle {
        LocalDaemonClient::forward_cleanup_handle(self)
    }

    fn shutdown(&self) -> BoxFuture<'_, ()> {
        Box::pin(LocalDaemonClient::shutdown(self))
    }

    fn patch_apply(
        &self,
        req: PatchApplyRequest,
    ) -> BoxFuture<'_, Result<PatchApplyResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::patch_apply(self, req))
    }

    fn image_read<'a>(
        &'a self,
        req: &'a ImageReadRequest,
    ) -> BoxFuture<'a, Result<crate::image_data::ImageData, DaemonClientError>> {
        Box::pin(LocalDaemonClient::image_read(self, req))
    }

    fn file_read<'a>(
        &'a self,
        req: &'a FileReadRequest,
        max_response_bytes: u64,
    ) -> BoxFuture<'a, Result<FileReadResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::file_read(self, req, max_response_bytes))
    }

    fn file_write(
        &self,
        req: FileWriteRequest,
    ) -> BoxFuture<'_, Result<FileWriteResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::file_write(self, req))
    }

    fn file_edit(
        &self,
        req: FileEditRequest,
    ) -> BoxFuture<'_, Result<FileEditResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::file_edit(self, req))
    }

    fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        Some(LocalDaemonClient::daemon_link(self))
    }
}
