use std::sync::Arc;

use remote_exec_mux::BoxedIo;
use remote_exec_proto::rpc::{
    FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse, FileWriteRequest,
    FileWriteResponse, ImageReadRequest, PatchApplyRequest, PatchApplyResponse, TargetInfoResponse,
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
        // This host ends with the broker. Wake its retained-owner cleanup rather
        // than leaving local processes on the daemon's reconnect retention TTL.
        self.state.cancel_shutdown();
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
        // The server has now registered owner expiry and stopped request-task
        // admission. Drain its source retirements, including physical readers.
        self.state.join_background_tasks().await;
    }

    pub async fn target_info(&self) -> Result<TargetInfoResponse, DaemonClientError> {
        Ok(remote_exec_daemon::target_info_response(&self.state))
    }

    pub fn daemon_link(&self) -> Arc<crate::daemon_link::DaemonLink> {
        self.loopback.link.clone()
    }

    pub async fn patch_apply(
        &self,
        req: PatchApplyRequest,
    ) -> Result<PatchApplyResponse, DaemonClientError> {
        remote_exec_host::patch::apply_patch_local(self.state.clone(), req)
            .await
            .map_err(map_host_rpc_error)
    }

    pub async fn image_read(
        &self,
        req: &ImageReadRequest,
    ) -> Result<crate::image_data::ImageData, DaemonClientError> {
        remote_exec_host::image::read_image_local(self.state.clone(), req.clone())
            .await
            .map(crate::image_data::ImageData::from)
            .map_err(map_local_image_error)
    }

    pub async fn file_read(
        &self,
        req: &FileReadRequest,
        max_response_bytes: u64,
    ) -> Result<FileReadResponse, DaemonClientError> {
        remote_exec_host::file::read_file_local(self.state.clone(), req.clone(), max_response_bytes)
            .await
            .map_err(map_local_file_error)
    }

    pub async fn file_write(
        &self,
        req: FileWriteRequest,
    ) -> Result<FileWriteResponse, DaemonClientError> {
        remote_exec_host::file::write_file_local(self.state.clone(), req)
            .await
            .map_err(map_local_file_error)
    }

    pub async fn file_edit(
        &self,
        req: FileEditRequest,
    ) -> Result<FileEditResponse, DaemonClientError> {
        remote_exec_host::file::edit_file_local(self.state.clone(), req)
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

    #[cfg(any(unix, windows))]
    #[tokio::test]
    async fn shutdown_retires_local_sources_and_joins_capture_with_handles_retained() {
        use std::time::Duration;

        use remote_exec_proto::rpc::ExecStartRequest;

        let root = tempfile::tempdir().unwrap();
        let mut config: crate::config::LocalTargetConfig =
            toml::from_str("default_workdir = \".\"").unwrap();
        config.default_workdir = root.path().to_path_buf();
        config.exec_replay.dir = root.path().join("replay");
        config.pty = remote_exec_host::PtyMode::None;
        #[cfg(unix)]
        let (shell, cmd) = ("/bin/sh", "printf ready; exec sleep 30");
        #[cfg(windows)]
        let (shell, cmd) = ("cmd.exe", "echo ready & ping -n 31 127.0.0.1 >nul");
        config.default_shell = Some(shell.into());
        let client = super::LocalDaemonClient::new(
            "00000000-0000-4000-8000-0000000000a1",
            &config,
            None,
            false,
        )
        .await
        .unwrap();
        let retained_client = client.clone();
        let retained_state = client.state.clone();
        let link = client.daemon_link();
        let pending = link
            .start_exec(
                ExecStartRequest {
                    cmd: cmd.into(),
                    workdir: None,
                    shell: None,
                    tty: false,
                    login: Some(false),
                },
                Duration::from_secs(5),
            )
            .await
            .unwrap();
        let session_id = pending.response().daemon_session_id.clone();
        let mut stream = pending.accept().await.unwrap();
        tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                if let crate::exec_stream::ExecEvent::Output { text, .. } = stream
                    .recv()
                    .await
                    .expect("local source should stay attached until readiness")
                {
                    if text.windows(5).any(|part| part == b"ready") {
                        break;
                    }
                }
            }
        })
        .await
        .unwrap();
        let output = retained_state.session_output(&session_id).await.unwrap();
        let replay = output.replay_path().unwrap().to_path_buf();
        assert!(!output.state().finished());
        assert!(output.attachment_count() > 0);
        assert!(replay.exists());

        tokio::time::timeout(Duration::from_secs(5), client.shutdown())
            .await
            .unwrap();
        // Keep the client, host state, output and subscription alive. Shutdown
        // must retire the source itself; neither Drop nor runtime teardown joins
        // the process reader/exit waiter on behalf of this owner.
        assert!(retained_state.session_output(&session_id).await.is_none());
        assert!(output.exit_status().is_some());
        assert_eq!(output.attachment_count(), 0);
        assert!(output.attach().is_none());
        assert!(!replay.exists());
        assert!(retained_state.shutdown_token().is_cancelled());
        retained_client.shutdown().await;
    }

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
