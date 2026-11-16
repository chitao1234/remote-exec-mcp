use std::sync::Arc;

use remote_exec_mux::BoxedIo;
use remote_exec_proto::rpc::{
    ExecStartRequest, FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse,
    FileWriteRequest, FileWriteResponse, ImageReadRequest, ImageReadResponse, PatchApplyRequest,
    PatchApplyResponse, TargetInfoResponse,
};

use crate::daemon_client::DaemonClientError;
use crate::port_forward::ForwardCleanupHandle;

#[derive(Clone)]
pub struct LocalDaemonClient {
    state: Arc<remote_exec_host::HostRuntimeState>,
    loopback: Arc<LocalLoopback>,
}

struct LocalLoopback {
    link: Arc<crate::daemon_link::DaemonLink>,
    cancel: tokio_util::sync::CancellationToken,
    cleanup: ForwardCleanupHandle,
    tasks: std::sync::Mutex<LoopbackTasks>,
}

// Also protects initialization failures before LocalLoopback exists.
struct LoopbackTasks {
    server: Option<tokio::task::JoinHandle<()>>,
    cleanup: Option<tokio::task::JoinHandle<()>>,
}

impl Drop for LoopbackTasks {
    fn drop(&mut self) {
        for task in [&mut self.server, &mut self.cleanup] {
            if let Some(task) = task.take() {
                task.abort();
            }
        }
    }
}

impl Drop for LocalLoopback {
    fn drop(&mut self) {
        self.cancel.cancel();
        self.link.close();
        self.cleanup.close();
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
        let server_task = tokio::spawn(async move {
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
        let mut tasks = LoopbackTasks {
            server: Some(server_task),
            cleanup: None,
        };
        let mut link = crate::daemon_link::DaemonLink::connect_io(
            crate::local::TARGET_NAME,
            Box::new(client_io) as BoxedIo,
            broker_id,
        )
        .await?;
        // Session operations pin the identity on the exact mux connection.
        // The embedded endpoint has no remote supervisor to fill this cache.
        link.initialize_metadata(crate::local::TARGET_NAME, None, None)?;
        link.activate().await?;
        let link = Arc::new(link);
        let (cleanup, worker) = ForwardCleanupHandle::local(&link, cancel.clone());
        tasks.cleanup = Some(tokio::spawn(worker.run()));
        Ok(Self {
            state,
            loopback: Arc::new(LocalLoopback {
                link,
                cancel,
                cleanup,
                tasks: std::sync::Mutex::new(tasks),
            }),
        })
    }

    pub(crate) fn forward_cleanup_handle(&self) -> ForwardCleanupHandle {
        self.loopback.cleanup.clone()
    }

    pub(crate) async fn shutdown(&self) {
        self.loopback.cancel.cancel();
        self.loopback.cleanup.close();
        self.loopback.link.close();
        let (server, cleanup) = {
            let mut tasks = self
                .loopback
                .tasks
                .lock()
                .unwrap_or_else(|p| p.into_inner());
            (tasks.server.take(), tasks.cleanup.take())
        };
        if let Some(task) = cleanup {
            let _ = task.await;
        }
        if let Some(task) = server {
            let _ = task.await;
        }
        self.loopback.link.wait_closed().await;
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

    pub(crate) async fn start_exec(
        &self,
        req: &ExecStartRequest,
    ) -> Result<crate::daemon_link::PendingExecStart, DaemonClientError> {
        self.loopback
            .link
            .start_exec(
                req,
                std::time::Duration::from_millis(
                    remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS,
                ),
            )
            .await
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
