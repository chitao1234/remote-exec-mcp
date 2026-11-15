use std::sync::Arc;

use remote_exec_mux::BoxedIo;
use remote_exec_proto::rpc::{
    ExecControlResponse, ExecStartRequest, ExecWriteRequest, FileEditRequest, FileEditResponse,
    FileReadRequest, FileReadResponse, FileWriteRequest, FileWriteResponse, ImageReadRequest,
    ImageReadResponse, PatchApplyRequest, PatchApplyResponse, TargetInfoResponse,
};

use crate::daemon_client::DaemonClientError;
use crate::exec_stream::ExecStream;

#[derive(Clone)]
pub struct LocalDaemonClient {
    state: Arc<remote_exec_host::HostRuntimeState>,
    loopback: Arc<LocalLoopback>,
}

struct LocalLoopback {
    link: Arc<crate::daemon_link::DaemonLink>,
    cancel: tokio_util::sync::CancellationToken,
}

impl Drop for LocalLoopback {
    fn drop(&mut self) {
        self.cancel.cancel();
    }
}

impl LocalDaemonClient {
    pub async fn new(
        broker_id: &str,
        config: &crate::config::LocalTargetConfig,
        sandbox: Option<remote_exec_proto::sandbox::FilesystemSandbox>,
        enable_transfer_compression: bool,
    ) -> anyhow::Result<Self> {
        Self::new_with_capabilities(
            broker_id,
            config,
            sandbox,
            enable_transfer_compression,
            true,
            true,
        )
        .await
    }

    pub async fn new_with_capabilities(
        broker_id: &str,
        config: &crate::config::LocalTargetConfig,
        sandbox: Option<remote_exec_proto::sandbox::FilesystemSandbox>,
        enable_transfer_compression: bool,
        allow_exec: bool,
        allow_apply_patch: bool,
    ) -> anyhow::Result<Self> {
        let mut host_config =
            config.host_runtime_config(broker_id, sandbox, enable_transfer_compression);
        host_config.allow_exec = allow_exec;
        host_config.allow_apply_patch = allow_apply_patch;
        if !allow_exec {
            host_config.allow_login_shell = false;
            host_config.pty = remote_exec_host::PtyMode::None;
        }
        let local_daemon_id = host_config.daemon_id.clone();
        let state = Arc::new(remote_exec_host::build_runtime_state(host_config)?);
        let (server_io, client_io) = tokio::io::duplex(64 * 1024);
        let cancel = tokio_util::sync::CancellationToken::new();
        let server_state = state.clone();
        let server_cancel = cancel.clone();
        let daemon_id = local_daemon_id;
        tokio::spawn(async move {
            remote_exec_daemon::serve_mux_connection(
                Box::new(server_io) as BoxedIo,
                (*server_state).clone(),
                Some(daemon_id),
                server_cancel,
                std::time::Duration::from_millis(
                    remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS,
                ),
            )
            .await;
        });
        let link = crate::daemon_link::DaemonLink::connect_io(
            crate::local::TARGET_NAME,
            Box::new(client_io) as BoxedIo,
            broker_id,
        )
        .await?;
        Ok(Self {
            state,
            loopback: Arc::new(LocalLoopback {
                link: Arc::new(link),
                cancel,
            }),
        })
    }

    pub async fn target_info(&self) -> Result<TargetInfoResponse, DaemonClientError> {
        Ok(remote_exec_host::target_info_response(
            &self.state,
            env!("REMOTE_EXEC_BUILD_VERSION"),
        ))
    }

    pub fn daemon_link(&self) -> Arc<crate::daemon_link::DaemonLink> {
        self.loopback.link.clone()
    }

    pub async fn exec_start(
        &self,
        req: &ExecStartRequest,
    ) -> Result<ExecControlResponse, DaemonClientError> {
        remote_exec_host::exec::exec_start_local(self.state.clone(), req.clone())
            .await
            .map_err(map_host_rpc_error)
    }

    pub async fn exec_write(
        &self,
        req: &ExecWriteRequest,
    ) -> Result<ExecControlResponse, DaemonClientError> {
        remote_exec_host::exec::exec_write_local(self.state.clone(), req.clone())
            .await
            .map_err(map_host_rpc_error)
    }

    pub async fn exec_terminate(
        &self,
        req: &remote_exec_proto::wire_contract::ExecTerminateRequest,
    ) -> Result<remote_exec_proto::wire_contract::ExecTerminateResponse, DaemonClientError> {
        remote_exec_host::exec::exec_terminate_local(
            self.state.clone(),
            req.daemon_session_id.clone(),
        )
        .await
        .map_err(map_host_rpc_error)
    }

    pub async fn attach_exec(
        &self,
        attach: &remote_exec_proto::wire_contract::ExecAttach,
    ) -> Result<ExecStream, DaemonClientError> {
        let Some(output) = self.state.session_output(&attach.daemon_session_id).await else {
            return Err(DaemonClientError::Rpc {
                error: remote_exec_proto::error::Error::new(
                    remote_exec_proto::rpc::RpcErrorCode::UnknownSession,
                    "Unknown daemon session",
                ),
            });
        };
        let Some(attachment) = output.attach() else {
            return Err(DaemonClientError::Rpc {
                error: remote_exec_proto::error::Error::new(
                    remote_exec_proto::rpc::RpcErrorCode::UnknownSession,
                    "Session output is no longer available",
                ),
            });
        };
        let tail = output.tail(attachment, attach.from_offset);
        let (event_tx, event_rx) = tokio::sync::mpsc::channel(64);
        let (ack_tx, mut ack_rx) =
            tokio::sync::mpsc::channel::<crate::exec_stream::ExecAckRequest>(64);
        let pump = tokio::spawn(async move {
            let mut tail = tail;
            while let Some(event) = tail.recv().await {
                if event_tx.send(event).await.is_err() {
                    break;
                }
            }
        });
        let ack_output = output.clone();
        let ack_state = self.state.clone();
        let ack_session_id = attach.daemon_session_id.clone();
        let ack = tokio::spawn(async move {
            while let Some(request) = ack_rx.recv().await {
                ack_output.acknowledge(request.through_offset).await;
                let output_state = ack_output.state();
                if request.terminal && output_state.finished() {
                    let _ = ack_state.retire_exec_session(&ack_session_id).await;
                    if let Some(written) = request.confirmed {
                        let _ = written.send(());
                    }
                    break;
                }
                if let Some(written) = request.confirmed {
                    let _ = written.send(());
                }
            }
        });
        Ok(ExecStream::new(event_rx, ack_tx, vec![pump, ack]))
    }

    pub async fn patch_apply(
        &self,
        req: &PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        remote_exec_host::patch::apply_patch_local(self.state.clone(), req.clone())
            .await
            .map_err(map_host_rpc_error)
    }

    pub async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<ImageReadResponse, DaemonClientError> {
        remote_exec_host::image::read_image_local(self.state.clone(), req.clone())
            .await
            .map_err(map_local_image_error)
    }

    pub async fn file_read(
        &self,
        req: &FileReadRequest,
    ) -> Result<FileReadResponse, DaemonClientError> {
        remote_exec_host::file::read_file_local(self.state.clone(), req.clone())
            .await
            .map_err(map_local_file_error)
    }

    pub async fn file_write(
        &self,
        req: &FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        remote_exec_host::file::write_file_local(self.state.clone(), req.clone())
            .await
            .map_err(map_local_file_error)
    }

    pub async fn file_edit(
        &self,
        req: &FileEditRequest,
    ) -> Result<FileEditResponse, DaemonClientError> {
        remote_exec_host::file::edit_file_local(self.state.clone(), req.clone())
            .await
            .map_err(map_local_file_error)
    }
}

pub(crate) fn map_local_image_error(err: remote_exec_host::ImageError) -> DaemonClientError {
    map_host_rpc_error(err.into())
}

pub(crate) fn map_local_file_error(err: remote_exec_host::FileError) -> DaemonClientError {
    map_host_rpc_error(err.into())
}

pub(crate) fn map_host_rpc_error(err: remote_exec_host::HostRpcError) -> DaemonClientError {
    DaemonClientError::Rpc { error: err }
}

#[cfg(test)]
mod tests {
    use remote_exec_proto::generated::contract::ErrorKind;
    use remote_exec_proto::rpc::RpcErrorCode;

    use super::DaemonClientError;

    #[test]
    fn host_internal_errors_preserve_the_structured_error() {
        let err = super::map_host_rpc_error(remote_exec_host::HostRpcError::internal(
            RpcErrorCode::Internal,
            "boom",
        ));

        assert!(matches!(
            &err,
            DaemonClientError::Rpc { error } if error.message == "boom"
        ));
        assert_eq!(err.rpc_code(), Some("internal_error"));
        assert_eq!(err.rpc_error_code(), Some(RpcErrorCode::Internal));
        assert!(
            matches!(err, DaemonClientError::Rpc { error } if error.kind == ErrorKind::Internal)
        );
    }
}
