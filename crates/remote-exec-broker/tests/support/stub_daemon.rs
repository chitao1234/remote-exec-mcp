use std::future::Future;
use std::sync::Arc;
use std::time::Duration;

use axum::Json;
use axum::extract::State;
use axum::http::StatusCode;
use axum::response::{IntoResponse, Response};
use futures_util::FutureExt;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{
    DaemonIdentity, ExecStartRequest, ExecWarning, ExecWriteRequest, FileEditRequest,
    FileReadRequest, FileWriteRequest, HealthCheckResponse, HealthStatus, ImageReadRequest,
    ImageReadResponse, PatchApplyRequest, PatchApplyResponse, RpcErrorBody, RpcErrorCode,
    TargetCapabilities, TargetInfoResponse,
};
use tokio::sync::Mutex;
use tokio::task::JoinHandle;

use super::test_helpers::DEFAULT_TEST_TARGET;

#[path = "stub_daemon_exec.rs"]
mod stub_daemon_exec;
#[path = "stub_daemon_file.rs"]
mod stub_daemon_file;
#[path = "stub_daemon_image.rs"]
mod stub_daemon_image;
pub(crate) use stub_daemon_exec::{ExecStartBehavior, ExecWriteBehavior};
pub(crate) use stub_daemon_exec::{set_exec_start_behavior, set_exec_write_behavior};
pub(crate) use stub_daemon_file::{
    StubFileEditResponse, StubFileReadResponse, StubFileWriteResponse, set_file_edit_response,
    set_file_read_response, set_file_write_response,
};
pub(crate) use stub_daemon_image::StubImageReadResponse;
pub(crate) use stub_daemon_image::set_image_read_response;

#[derive(Clone)]
pub(crate) struct StubDaemonState {
    pub(super) forward: Arc<super::forward_stub::ForwardStub>,
    pub(super) transcript_dir: Arc<tempfile::TempDir>,
    pub(super) transcripts:
        Arc<tokio::sync::OnceCell<remote_exec_host::exec::transcript_store::TranscriptStore>>,
    pub(super) exec_attach_delay: Arc<Mutex<Duration>>,
    pub(super) exec_attach_blocked: tokio::sync::watch::Sender<bool>,
    pub(super) exec_start_delay: Arc<Mutex<Duration>>,
    pub(super) exec_finished: tokio::sync::watch::Sender<bool>,
    pub(super) exec_active: Arc<std::sync::atomic::AtomicBool>,
    pub(super) exec_attach_calls: Arc<std::sync::atomic::AtomicUsize>,
    pub(super) exec_initial_ack_calls: Arc<std::sync::atomic::AtomicUsize>,
    pub(super) exec_terminate_calls: Arc<std::sync::atomic::AtomicUsize>,
    pub(super) target: String,
    pub(super) welcome_daemon_id: Arc<Mutex<String>>,
    pub(super) daemon_instance_id: Arc<Mutex<String>>,
    pub(super) daemon_session_id: Arc<Mutex<String>>,
    target_hostname: String,
    target_platform: String,
    target_arch: String,
    target_supports_pty: bool,
    pub(super) target_supports_transfer_compression: bool,
    target_supports_port_forward: bool,
    target_supports_file_tools: bool,
    pub(super) exec_write_behavior: Arc<Mutex<ExecWriteBehavior>>,
    pub(super) exec_start_behavior: Arc<Mutex<ExecStartBehavior>>,
    pub(super) exec_start_warnings: Arc<Mutex<Vec<ExecWarning>>>,
    pub(super) exec_start_calls: Arc<Mutex<usize>>,
    pub(super) target_info_calls: Arc<Mutex<usize>>,
    pub(super) health_calls: Arc<Mutex<usize>>,
    pub(super) health_response: Arc<Mutex<StubHealthResponse>>,
    pub(super) last_exec_write_request: Arc<Mutex<Option<ExecWriteRequest>>>,
    pub(super) last_patch_request: Arc<Mutex<Option<PatchApplyRequest>>>,
    pub(super) last_file_read_request: Arc<Mutex<Option<remote_exec_proto::rpc::FileReadRequest>>>,
    pub(super) last_file_write_request:
        Arc<Mutex<Option<remote_exec_proto::rpc::FileWriteRequest>>>,
    pub(super) last_file_edit_request: Arc<Mutex<Option<remote_exec_proto::rpc::FileEditRequest>>>,
    pub(super) image_read_response: Arc<Mutex<StubImageReadResponse>>,
    pub(super) file_read_response: Arc<Mutex<StubFileReadResponse>>,
    pub(super) file_write_response: Arc<Mutex<StubFileWriteResponse>>,
    pub(super) file_edit_response: Arc<Mutex<StubFileEditResponse>>,
    background_tasks: Arc<Mutex<Vec<JoinHandle<()>>>>,
}

#[derive(Debug, Clone)]
pub(crate) enum StubHealthResponse {
    Ok,
    DelayedOk {
        delay: Duration,
    },
    RpcError {
        status: StatusCode,
        body: RpcErrorBody,
    },
}

pub(super) fn stub_daemon_state(
    target: &str,
    exec_write_behavior: ExecWriteBehavior,
    platform: &str,
    supports_pty: bool,
) -> StubDaemonState {
    StubDaemonState {
        forward: Arc::new(super::forward_stub::ForwardStub::default()),
        transcript_dir: Arc::new(tempfile::tempdir().unwrap()),
        transcripts: Arc::new(tokio::sync::OnceCell::new()),
        exec_attach_delay: Arc::new(Mutex::new(Duration::ZERO)),
        exec_attach_blocked: tokio::sync::watch::channel(false).0,
        exec_start_delay: Arc::new(Mutex::new(Duration::ZERO)),
        exec_finished: tokio::sync::watch::channel(false).0,
        exec_active: Arc::new(std::sync::atomic::AtomicBool::new(false)),
        exec_attach_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        exec_initial_ack_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        exec_terminate_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        target: target.to_string(),
        welcome_daemon_id: Arc::new(Mutex::new("stub-daemon".to_string())),
        daemon_instance_id: Arc::new(Mutex::new(remote_exec_host::ids::new_instance_id())),
        daemon_session_id: Arc::new(Mutex::new(remote_exec_host::ids::new_exec_session_id())),
        target_hostname: format!("{target}-host"),
        target_platform: platform.to_string(),
        target_arch: "x86_64".to_string(),
        target_supports_pty: supports_pty,
        target_supports_transfer_compression: true,
        target_supports_port_forward: false,
        target_supports_file_tools: true,
        exec_write_behavior: Arc::new(Mutex::new(exec_write_behavior)),
        exec_start_behavior: Arc::new(Mutex::new(ExecStartBehavior::Success)),
        exec_start_warnings: Arc::new(Mutex::new(Vec::new())),
        exec_start_calls: Arc::new(Mutex::new(0)),
        target_info_calls: Arc::new(Mutex::new(0)),
        health_calls: Arc::new(Mutex::new(0)),
        health_response: Arc::new(Mutex::new(StubHealthResponse::Ok)),
        last_exec_write_request: Arc::new(Mutex::new(None)),
        last_patch_request: Arc::new(Mutex::new(None)),
        last_file_read_request: Arc::new(Mutex::new(None)),
        last_file_write_request: Arc::new(Mutex::new(None)),
        last_file_edit_request: Arc::new(Mutex::new(None)),
        image_read_response: Arc::new(Mutex::new(StubImageReadResponse::Success(
            ImageReadResponse {
                image_url: "data:image/png;base64,AAAA".to_string(),
                detail: None,
            },
        ))),
        file_read_response: Arc::new(Mutex::new(StubFileReadResponse::Success(
            remote_exec_proto::rpc::FileReadResponse {
                output: "1: hello\n\n(EOF reached, file has 1 lines)".to_string(),
                lines_returned: 1,
                total_lines: 1,
                eof: true,
            },
        ))),
        file_write_response: Arc::new(Mutex::new(StubFileWriteResponse::Success(
            remote_exec_proto::rpc::FileWriteResponse {
                created: false,
                line_count: 1,
            },
        ))),
        file_edit_response: Arc::new(Mutex::new(StubFileEditResponse::Success(
            remote_exec_proto::rpc::FileEditResponse {
                replacements: 1,
                line_count: 1,
            },
        ))),
        background_tasks: Arc::new(Mutex::new(Vec::new())),
    }
}

pub(super) fn set_transfer_compression_support(state: &mut StubDaemonState, enabled: bool) {
    state.target_supports_transfer_compression = enabled;
}

pub(super) fn set_port_forward_support(state: &mut StubDaemonState, enabled: bool, _version: u32) {
    state.target_supports_port_forward = enabled;
}

pub(super) fn set_file_tool_support(state: &mut StubDaemonState, enabled: bool) {
    state.target_supports_file_tools = enabled;
}

pub(crate) async fn set_health_response(state: &StubDaemonState, response: StubHealthResponse) {
    *state.health_response.lock().await = response;
}

async fn spawn_stub_task(
    state: &StubDaemonState,
    name: &'static str,
    task: impl Future<Output = anyhow::Result<()>> + Send + 'static,
) {
    let handle = tokio::spawn(async move {
        match std::panic::AssertUnwindSafe(task).catch_unwind().await {
            Ok(Ok(())) => {}
            Ok(Err(err)) => panic!("stub daemon background task `{name}` failed: {err:?}"),
            Err(payload) => std::panic::resume_unwind(payload),
        }
    });
    state.background_tasks.lock().await.push(handle);
}

pub(crate) async fn assert_no_stub_task_panics(state: &StubDaemonState) {
    super::tunnel_drop_proxy::assert_no_background_task_panics(
        &state.background_tasks,
        "stub daemon background task panicked",
    )
    .await;
}

pub(super) async fn spawn_plain_http_stub_daemon() -> (std::net::SocketAddr, StubDaemonState) {
    spawn_plain_http_daemon(ExecWriteBehavior::Success).await
}

pub(super) async fn spawn_plain_http_retryable_exec_write_daemon()
-> (std::net::SocketAddr, StubDaemonState) {
    spawn_plain_http_daemon(ExecWriteBehavior::TemporaryFailureOnce).await
}

pub(super) async fn spawn_plain_http_unknown_session_exec_write_daemon()
-> (std::net::SocketAddr, StubDaemonState) {
    spawn_plain_http_daemon(ExecWriteBehavior::UnknownSession).await
}

async fn spawn_plain_http_daemon(
    exec_write_behavior: ExecWriteBehavior,
) -> (std::net::SocketAddr, StubDaemonState) {
    spawn_plain_http_daemon_with_platform(exec_write_behavior, "linux", true).await
}

pub(super) async fn spawn_plain_http_daemon_with_platform(
    exec_write_behavior: ExecWriteBehavior,
    platform: &str,
    supports_pty: bool,
) -> (std::net::SocketAddr, StubDaemonState) {
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let state = stub_daemon_state(
        DEFAULT_TEST_TARGET,
        exec_write_behavior,
        platform,
        supports_pty,
    );
    spawn_named_plain_http_daemon_on_listener(listener, state.clone()).await;
    (addr, state)
}

pub(super) async fn spawn_named_plain_http_daemon_on_addr(
    addr: std::net::SocketAddr,
    state: StubDaemonState,
) {
    let listener = tokio::net::TcpListener::bind(addr).await.unwrap();
    spawn_named_plain_http_daemon_on_listener(listener, state).await;
}

pub(super) async fn spawn_named_plain_http_daemon_on_listener(
    listener: tokio::net::TcpListener,
    state: StubDaemonState,
) {
    let task_state = state.clone();
    let server_state = state.clone();
    spawn_stub_task(&task_state, "mux-server", async move {
        loop {
            let (stream, _) = listener.accept().await?;
            let connection_state = server_state.clone();
            tokio::spawn(async move {
                if let Err(error) = serve_mux_connection(stream, connection_state).await {
                    tracing::debug!(%error, "stub mux connection ended");
                }
            });
        }
        #[allow(unreachable_code)]
        Ok::<(), anyhow::Error>(())
    })
    .await;
    assert_no_stub_task_panics(&task_state).await;
}

pub(crate) async fn spawn_plain_http_stub_on_listener(
    listener: tokio::net::TcpListener,
    state: StubDaemonState,
) {
    spawn_named_plain_http_daemon_on_listener(listener, state).await;
}

async fn health(State(state): State<StubDaemonState>) -> Response {
    *state.health_calls.lock().await += 1;
    match state.health_response.lock().await.clone() {
        StubHealthResponse::Ok => Json(HealthCheckResponse {
            status: HealthStatus::Ok,
            daemon_version: "0.1.0".to_string(),
            daemon_instance_id: state.daemon_instance_id.lock().await.clone(),
        })
        .into_response(),
        StubHealthResponse::DelayedOk { delay } => {
            tokio::time::sleep(delay).await;
            Json(HealthCheckResponse {
                status: HealthStatus::Ok,
                daemon_version: "0.1.0".to_string(),
                daemon_instance_id: state.daemon_instance_id.lock().await.clone(),
            })
            .into_response()
        }
        StubHealthResponse::RpcError { status, body } => (status, Json(body)).into_response(),
    }
}

async fn target_info(State(state): State<StubDaemonState>) -> Json<TargetInfoResponse> {
    *state.target_info_calls.lock().await += 1;
    let daemon_instance_id = state.daemon_instance_id.lock().await.clone();

    Json(TargetInfoResponse {
        exec_yield_policy: remote_exec_host::config::YieldTimeConfig::default().into(),
        daemon_id: "stub-daemon".to_string(),
        target: state.target,
        daemon_instance_id,
        identity: DaemonIdentity {
            daemon_version: "0.1.0".to_string(),
            hostname: state.target_hostname,
            platform: state.target_platform,
            arch: state.target_arch,
        },
        capabilities: TargetCapabilities {
            supports_pty: state.target_supports_pty,
            supports_port_forward: state.target_supports_port_forward,
            supports_exec: true,
            supports_apply_patch: true,
            supports_file_tools: state.target_supports_file_tools,
        },
        supports_image_read: true,
        supports_transfer_compression: state.target_supports_transfer_compression,
    })
}

async fn patch_apply(
    State(state): State<StubDaemonState>,
    Json(req): Json<PatchApplyRequest>,
) -> Result<Json<PatchApplyResponse>, (StatusCode, Json<RpcErrorBody>)> {
    *state.last_patch_request.lock().await = Some(req.clone());
    let lines = req.patch.lines().collect::<Vec<_>>();
    if lines.first().copied().map(trim_horizontal) != Some("*** Begin Patch") {
        return Err((
            StatusCode::BAD_REQUEST,
            Json(RpcErrorBody::new(
                RpcErrorCode::PatchFailed,
                "invalid patch header",
            )),
        ));
    }
    if lines.last().copied().map(trim_horizontal) != Some("*** End Patch") {
        return Err((
            StatusCode::BAD_REQUEST,
            Json(RpcErrorBody::new(
                RpcErrorCode::PatchFailed,
                "invalid patch footer",
            )),
        ));
    }

    let daemon_instance_id = state.daemon_instance_id.lock().await.clone();
    Ok(Json(PatchApplyResponse {
        output: "Success. Updated the following files:\nA hello.txt\n".to_string(),
        daemon_instance_id: Some(daemon_instance_id),
        updated_paths: vec!["A hello.txt".to_string()],
        environment_id: None,
    }))
}

fn trim_horizontal(value: &str) -> &str {
    value.trim_matches([' ', '\t'])
}

async fn serve_mux_connection(
    stream: tokio::net::TcpStream,
    state: StubDaemonState,
) -> anyhow::Result<()> {
    let (_handle, mut inbound, mut connection_state) =
        remote_exec_mux::start_server(Box::new(stream), yamux::Config::default());
    let Some(mut control) = inbound.recv().await else {
        return Ok(());
    };
    let _hello = remote_exec_mux::read_hello(&mut control).await?;
    remote_exec_mux::write_welcome(&mut control, &stub_welcome(&state).await).await?;
    tokio::io::AsyncWriteExt::shutdown(&mut control).await?;

    loop {
        tokio::select! {
            changed = connection_state.changed() => {
                if changed.is_err()
                    || matches!(&*connection_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                {
                    break;
                }
            }
            stream = inbound.recv() => {
                let Some(mut stream) = stream else { break };
                let state = state.clone();
                tokio::spawn(async move {
                    if let Err(error) = handle_stub_stream(&mut stream, state).await {
                        tracing::debug!(%error, "stub mux stream ended");
                    }
                });
            }
        }
    }
    Ok(())
}

async fn stub_welcome(state: &StubDaemonState) -> remote_exec_proto::wire_contract::Welcome {
    let daemon_instance_id = state.daemon_instance_id.lock().await.clone();
    let mut capabilities = vec!["mux".to_string(), "rpc".to_string()];
    if state.target_supports_file_tools {
        capabilities.push("file".to_string());
    }
    if state.target_supports_port_forward {
        capabilities.push("forward".to_string());
    }
    capabilities.push("exec".to_string());
    capabilities.push("exec_stream".to_string());
    capabilities.push("transcript_sink".to_string());
    capabilities.push("apply_patch".to_string());
    capabilities.push("image".to_string());
    if state.target_supports_pty {
        capabilities.push("pty".to_string());
    }
    remote_exec_proto::wire_contract::Welcome {
        protocol_version: remote_exec_proto::generated::contract::PROTOCOL_VERSION,
        daemon_id: state.welcome_daemon_id.lock().await.clone(),
        instance_id: remote_exec_proto::wire_contract::InstanceId(parse_instance_id_from_string(
            &daemon_instance_id,
        )),
        connection_id: format!("stub-{}", daemon_instance_id),
        capabilities,
    }
}

fn parse_instance_id_from_string(value: &str) -> [u8; 16] {
    let raw = value.strip_prefix("inst_").unwrap_or(value).as_bytes();
    let mut bytes = [0u8; 16];
    for (index, byte) in bytes.iter_mut().enumerate() {
        let high = hex_nibble(raw.get(index * 2).copied().unwrap_or(b'0'));
        let low = hex_nibble(raw.get(index * 2 + 1).copied().unwrap_or(b'0'));
        *byte = (high << 4) | low;
    }
    bytes
}

fn hex_nibble(value: u8) -> u8 {
    match value {
        b'0'..=b'9' => value - b'0',
        b'a'..=b'f' => value - b'a' + 10,
        b'A'..=b'F' => value - b'A' + 10,
        _ => 0,
    }
}

async fn handle_stub_stream(
    stream: &mut remote_exec_mux::MuxStream,
    state: StubDaemonState,
) -> anyhow::Result<()> {
    let (kind, body) = remote_exec_mux::read_frame(stream).await?;
    if matches!(
        kind,
        MessageKind::ForwardRegister | MessageKind::ForwardRemove | MessageKind::ForwardDial
    ) {
        return state.forward.handle(stream, kind, &body).await;
    }
    if kind == MessageKind::ExecAttach {
        return stub_daemon_exec::attach(stream, state, &body).await;
    }
    if kind == MessageKind::TranscriptOpen {
        return stub_daemon_exec::transcript(stream, state, &body).await;
    }
    let Some(operation) = remote_exec_mux::RpcOperation::from_request_kind(kind) else {
        let error = remote_exec_proto::error::Error::new(
            remote_exec_proto::rpc::RpcErrorCode::BadRequest,
            format!("unexpected request kind {}", kind.name()),
        );
        remote_exec_mux::write_error(stream, &error).await?;
        return Ok(());
    };
    let response_kind = operation.response_kind();
    match operation {
        remote_exec_mux::RpcOperation::TargetInfo => {
            let Json(response) = target_info(State(state)).await;
            remote_exec_mux::write_json(stream, response_kind, &response).await?;
        }
        remote_exec_mux::RpcOperation::ExecStart => {
            let request: ExecStartRequest = serde_json::from_slice(&body)?;
            let response = stub_daemon_exec::exec_start(State(state.clone()), Json(request)).await;
            let session_id = state.daemon_session_id.lock().await.clone();
            let delay = *state.exec_start_delay.lock().await;
            let mut byte = [0u8; 1];
            let response_sent = tokio::select! {
                _ = tokio::time::sleep(delay) => write_stub_response(stream, response_kind, response).await,
                _ = tokio::io::AsyncReadExt::read(stream, &mut byte) => Err(anyhow::anyhow!("start cancelled before response")),
            };
            let accepted = match response_sent {
                Ok(()) => remote_exec_mux::read_frame(stream).await.ok(),
                Err(_) => None,
            };
            let valid = accepted.as_ref().is_some_and(|(kind, body)| {
                *kind == MessageKind::ExecAck
                    && serde_json::from_slice::<remote_exec_proto::wire_contract::ExecAck>(body)
                        .is_ok_and(|ack| ack.through_offset == 0 && !ack.terminal)
            });
            if !valid {
                if *state.daemon_session_id.lock().await == session_id {
                    state
                        .exec_active
                        .store(false, std::sync::atomic::Ordering::Release);
                    state.exec_finished.send_replace(true);
                }
                return Ok(());
            }
            state
                .exec_initial_ack_calls
                .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
            let attach = remote_exec_proto::wire_contract::ExecAttach {
                daemon_session_id: session_id,
                from_offset: 0,
            };
            return stub_daemon_exec::attach(stream, state, &serde_json::to_vec(&attach)?).await;
        }
        remote_exec_mux::RpcOperation::ExecWrite => {
            let request: ExecWriteRequest = serde_json::from_slice(&body)?;
            match stub_daemon_exec::exec_write(State(state), Json(request)).await {
                Ok(response) => {
                    write_stub_response(stream, response_kind, response).await?;
                }
                Err((_, Json(body))) => {
                    write_stub_error(stream, body).await?;
                }
            }
        }
        remote_exec_mux::RpcOperation::ExecTerminate => {
            state
                .exec_terminate_calls
                .fetch_add(1, std::sync::atomic::Ordering::AcqRel);
            let request: remote_exec_proto::wire_contract::ExecTerminateRequest =
                serde_json::from_slice(&body)?;
            if request.daemon_session_id == *state.daemon_session_id.lock().await
                && state.exec_active.load(std::sync::atomic::Ordering::Acquire)
            {
                state.exec_finished.send_replace(true);
                remote_exec_mux::write_json(
                    stream,
                    MessageKind::ExecTerminateResponse,
                    &remote_exec_proto::wire_contract::ExecTerminateResponse { terminated: true },
                )
                .await?;
            } else {
                remote_exec_mux::write_error(
                    stream,
                    &remote_exec_proto::error::Error::new(
                        RpcErrorCode::UnknownSession,
                        "Unknown daemon session",
                    ),
                )
                .await?;
            }
        }
        remote_exec_mux::RpcOperation::PatchApply => {
            let request: PatchApplyRequest = serde_json::from_slice(&body)?;
            match patch_apply(State(state), Json(request)).await {
                Ok(Json(response)) => {
                    remote_exec_mux::write_json(stream, response_kind, &response).await?;
                }
                Err((_, Json(body))) => write_stub_error(stream, body).await?,
            }
        }
        remote_exec_mux::RpcOperation::ImageRead => {
            let request: ImageReadRequest = serde_json::from_slice(&body)?;
            match stub_daemon_image::image_read(State(state), Json(request)).await {
                Ok(Json(response)) => {
                    remote_exec_mux::write_json(stream, response_kind, &response).await?;
                }
                Err((_, Json(body))) => write_stub_error(stream, body).await?,
            }
        }
        remote_exec_mux::RpcOperation::FileRead => {
            let request: FileReadRequest = serde_json::from_slice(&body)?;
            match stub_daemon_file::file_read(State(state), Json(request)).await {
                Ok(Json(response)) => {
                    remote_exec_mux::write_json(stream, response_kind, &response).await?;
                }
                Err((_, Json(body))) => write_stub_error(stream, body).await?,
            }
        }
        remote_exec_mux::RpcOperation::FileWrite => {
            let request: FileWriteRequest = serde_json::from_slice(&body)?;
            match stub_daemon_file::file_write(State(state), Json(request)).await {
                Ok(Json(response)) => {
                    remote_exec_mux::write_json(stream, response_kind, &response).await?;
                }
                Err((_, Json(body))) => write_stub_error(stream, body).await?,
            }
        }
        remote_exec_mux::RpcOperation::FileEdit => {
            let request: FileEditRequest = serde_json::from_slice(&body)?;
            match stub_daemon_file::file_edit(State(state), Json(request)).await {
                Ok(Json(response)) => {
                    remote_exec_mux::write_json(stream, response_kind, &response).await?;
                }
                Err((_, Json(body))) => write_stub_error(stream, body).await?,
            }
        }
    }
    let _ = tokio::io::AsyncWriteExt::shutdown(stream).await;
    Ok(())
}

async fn write_stub_response(
    stream: &mut remote_exec_mux::MuxStream,
    kind: MessageKind,
    response: axum::response::Response,
) -> anyhow::Result<()> {
    let status = response.status();
    let bytes = axum::body::to_bytes(response.into_body(), usize::MAX).await?;
    if status.is_success() {
        remote_exec_mux::write_frame(stream, kind, &bytes).await?;
        Ok(())
    } else {
        let body: RpcErrorBody = serde_json::from_slice(&bytes)?;
        write_stub_error(stream, body).await
    }
}

async fn write_stub_error(
    stream: &mut remote_exec_mux::MuxStream,
    body: RpcErrorBody,
) -> anyhow::Result<()> {
    let wire_code = body.wire_code().to_string();
    let error = match body.code() {
        Some(code) => remote_exec_proto::error::Error::new(code, body.message),
        None => remote_exec_proto::error::Error::unknown(wire_code, body.message),
    };
    remote_exec_mux::write_error(stream, &error).await?;
    Ok(())
}
