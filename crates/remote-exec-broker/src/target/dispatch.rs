use std::sync::Arc;

use futures_util::future::BoxFuture;
use remote_exec_proto::rpc::{
    ExecControlResponse, ExecStartRequest, ExecWriteRequest, FileEditRequest, FileEditResponse,
    FileReadRequest, FileReadResponse, FileWriteRequest, FileWriteResponse, ImageReadRequest,
    ImageReadResponse, PatchApplyRequest, PatchApplyResponse, TargetInfoResponse,
};

use crate::daemon_client::{DaemonClient, DaemonClientError};
use crate::local::backend::LocalDaemonClient;

#[derive(Clone)]
pub(crate) struct TargetBackend {
    client: Arc<dyn TargetBackendClient>,
}

trait TargetBackendClient: Send + Sync {
    fn target_info(&self) -> BoxFuture<'_, Result<TargetInfoResponse, DaemonClientError>>;

    fn start_exec<'a>(
        &'a self,
        req: &'a ExecStartRequest,
    ) -> BoxFuture<'a, Result<crate::daemon_link::PendingExecStart, DaemonClientError>>;

    fn exec_write<'a>(
        &'a self,
        req: &'a ExecWriteRequest,
    ) -> BoxFuture<'a, Result<ExecControlResponse, DaemonClientError>>;

    fn exec_terminate<'a>(
        &'a self,
        req: &'a remote_exec_proto::wire_contract::ExecTerminateRequest,
    ) -> BoxFuture<
        'a,
        Result<remote_exec_proto::wire_contract::ExecTerminateResponse, DaemonClientError>,
    >;

    fn attach_exec<'a>(
        &'a self,
        attach: &'a remote_exec_proto::wire_contract::ExecAttach,
    ) -> BoxFuture<'a, Result<Option<crate::exec_stream::ExecStream>, DaemonClientError>> {
        let _ = attach;
        Box::pin(async { Ok(None) })
    }

    fn open_transcript_sink<'a>(
        &'a self,
        public_session_id: &'a str,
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
        let _ = public_session_id;
        Box::pin(async { Ok(None) })
    }

    fn patch_apply<'a>(
        &'a self,
        req: &'a PatchApplyRequest,
    ) -> BoxFuture<'a, Result<PatchApplyResponse, DaemonClientError>>;

    fn image_read<'a>(
        &'a self,
        req: &'a ImageReadRequest,
    ) -> BoxFuture<'a, Result<ImageReadResponse, DaemonClientError>>;

    fn file_read<'a>(
        &'a self,
        req: &'a FileReadRequest,
    ) -> BoxFuture<'a, Result<FileReadResponse, DaemonClientError>>;

    fn file_write<'a>(
        &'a self,
        req: &'a FileWriteRequest,
    ) -> BoxFuture<'a, Result<FileWriteResponse, DaemonClientError>>;

    fn file_edit<'a>(
        &'a self,
        req: &'a FileEditRequest,
    ) -> BoxFuture<'a, Result<FileEditResponse, DaemonClientError>>;

    fn remote_client(&self) -> Option<&DaemonClient> {
        None
    }

    fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        None
    }
}

impl TargetBackend {
    pub(crate) async fn start_exec(
        &self,
        req: &ExecStartRequest,
    ) -> Result<crate::daemon_link::PendingExecStart, DaemonClientError> {
        self.client.start_exec(req).await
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

    pub(crate) async fn target_info(&self) -> Result<TargetInfoResponse, DaemonClientError> {
        self.client.target_info().await
    }

    pub(crate) async fn exec_write(
        &self,
        req: &ExecWriteRequest,
    ) -> Result<ExecControlResponse, DaemonClientError> {
        self.client.exec_write(req).await
    }

    pub(crate) async fn exec_terminate(
        &self,
        req: &remote_exec_proto::wire_contract::ExecTerminateRequest,
    ) -> Result<remote_exec_proto::wire_contract::ExecTerminateResponse, DaemonClientError> {
        self.client.exec_terminate(req).await
    }

    pub(crate) async fn attach_exec(
        &self,
        attach: &remote_exec_proto::wire_contract::ExecAttach,
    ) -> Result<Option<crate::exec_stream::ExecStream>, DaemonClientError> {
        self.client.attach_exec(attach).await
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
        self.client.open_transcript_sink(public_session_id).await
    }

    pub(crate) fn rotate_connection_if_idle(&self, min_age: std::time::Duration) -> bool {
        self.client
            .remote_client()
            .is_some_and(|client| client.rotate_connection_if_idle(min_age))
    }

    pub(crate) async fn patch_apply(
        &self,
        req: &PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        self.client.patch_apply(req).await
    }

    pub(crate) async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<ImageReadResponse, DaemonClientError> {
        self.client.image_read(req).await
    }

    pub(crate) async fn file_read(
        &self,
        req: &FileReadRequest,
    ) -> Result<FileReadResponse, DaemonClientError> {
        self.client.file_read(req).await
    }

    pub(crate) async fn file_write(
        &self,
        req: &FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        self.client.file_write(req).await
    }

    pub(crate) async fn file_edit(
        &self,
        req: &FileEditRequest,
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
    fn start_exec<'a>(
        &'a self,
        req: &'a ExecStartRequest,
    ) -> BoxFuture<'a, Result<crate::daemon_link::PendingExecStart, DaemonClientError>> {
        Box::pin(DaemonClient::start_exec(self, req))
    }
    fn target_info(&self) -> BoxFuture<'_, Result<TargetInfoResponse, DaemonClientError>> {
        Box::pin(DaemonClient::target_info(self))
    }

    fn exec_write<'a>(
        &'a self,
        req: &'a ExecWriteRequest,
    ) -> BoxFuture<'a, Result<ExecControlResponse, DaemonClientError>> {
        Box::pin(DaemonClient::exec_write(self, req))
    }

    fn exec_terminate<'a>(
        &'a self,
        req: &'a remote_exec_proto::wire_contract::ExecTerminateRequest,
    ) -> BoxFuture<
        'a,
        Result<remote_exec_proto::wire_contract::ExecTerminateResponse, DaemonClientError>,
    > {
        Box::pin(DaemonClient::exec_terminate(self, req))
    }

    fn attach_exec<'a>(
        &'a self,
        attach: &'a remote_exec_proto::wire_contract::ExecAttach,
    ) -> BoxFuture<'a, Result<Option<crate::exec_stream::ExecStream>, DaemonClientError>> {
        Box::pin(DaemonClient::attach_exec(self, attach))
    }

    fn open_transcript_sink<'a>(
        &'a self,
        public_session_id: &'a str,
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
        Box::pin(DaemonClient::open_transcript_sink(self, public_session_id))
    }

    fn patch_apply<'a>(
        &'a self,
        req: &'a PatchApplyRequest,
    ) -> BoxFuture<'a, Result<PatchApplyResponse, DaemonClientError>> {
        Box::pin(DaemonClient::patch_apply(self, req))
    }

    fn image_read<'a>(
        &'a self,
        req: &'a ImageReadRequest,
    ) -> BoxFuture<'a, Result<ImageReadResponse, DaemonClientError>> {
        Box::pin(DaemonClient::image_read(self, req))
    }

    fn file_read<'a>(
        &'a self,
        req: &'a FileReadRequest,
    ) -> BoxFuture<'a, Result<FileReadResponse, DaemonClientError>> {
        Box::pin(DaemonClient::file_read(self, req))
    }

    fn file_write<'a>(
        &'a self,
        req: &'a FileWriteRequest,
    ) -> BoxFuture<'a, Result<FileWriteResponse, DaemonClientError>> {
        Box::pin(DaemonClient::file_write(self, req))
    }

    fn file_edit<'a>(
        &'a self,
        req: &'a FileEditRequest,
    ) -> BoxFuture<'a, Result<FileEditResponse, DaemonClientError>> {
        Box::pin(DaemonClient::file_edit(self, req))
    }

    fn remote_client(&self) -> Option<&DaemonClient> {
        Some(self)
    }

    fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        DaemonClient::daemon_link(self)
    }
}

impl TargetBackendClient for LocalDaemonClient {
    fn start_exec<'a>(
        &'a self,
        req: &'a ExecStartRequest,
    ) -> BoxFuture<'a, Result<crate::daemon_link::PendingExecStart, DaemonClientError>> {
        Box::pin(LocalDaemonClient::start_exec(self, req))
    }
    fn target_info(&self) -> BoxFuture<'_, Result<TargetInfoResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::target_info(self))
    }

    fn exec_write<'a>(
        &'a self,
        req: &'a ExecWriteRequest,
    ) -> BoxFuture<'a, Result<ExecControlResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::exec_write(self, req))
    }

    fn exec_terminate<'a>(
        &'a self,
        req: &'a remote_exec_proto::wire_contract::ExecTerminateRequest,
    ) -> BoxFuture<
        'a,
        Result<remote_exec_proto::wire_contract::ExecTerminateResponse, DaemonClientError>,
    > {
        Box::pin(LocalDaemonClient::exec_terminate(self, req))
    }

    fn attach_exec<'a>(
        &'a self,
        attach: &'a remote_exec_proto::wire_contract::ExecAttach,
    ) -> BoxFuture<'a, Result<Option<crate::exec_stream::ExecStream>, DaemonClientError>> {
        Box::pin(async move { LocalDaemonClient::attach_exec(self, attach).await.map(Some) })
    }

    fn patch_apply<'a>(
        &'a self,
        req: &'a PatchApplyRequest,
    ) -> BoxFuture<'a, Result<PatchApplyResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::patch_apply(self, req))
    }

    fn image_read<'a>(
        &'a self,
        req: &'a ImageReadRequest,
    ) -> BoxFuture<'a, Result<ImageReadResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::image_read(self, req))
    }

    fn file_read<'a>(
        &'a self,
        req: &'a FileReadRequest,
    ) -> BoxFuture<'a, Result<FileReadResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::file_read(self, req))
    }

    fn file_write<'a>(
        &'a self,
        req: &'a FileWriteRequest,
    ) -> BoxFuture<'a, Result<FileWriteResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::file_write(self, req))
    }

    fn file_edit<'a>(
        &'a self,
        req: &'a FileEditRequest,
    ) -> BoxFuture<'a, Result<FileEditResponse, DaemonClientError>> {
        Box::pin(LocalDaemonClient::file_edit(self, req))
    }

    fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        Some(LocalDaemonClient::daemon_link(self))
    }
}
