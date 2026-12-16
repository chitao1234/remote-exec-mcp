use remote_exec_mux::write_message;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;
use std::future::Future;
use std::sync::Arc;
use std::time::Duration;

use futures_util::FutureExt;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{
    DaemonIdentity, ExecWarning, ExecWriteRequest, ImageReadResponse, PatchApplyRequest,
    PatchApplyResponse, RpcErrorCode, TargetCapabilities, TargetInfoResponse,
};
use tokio::sync::Mutex;
use tokio::task::JoinHandle;

use super::test_helpers::DEFAULT_TEST_TARGET;
use remote_exec_proto::error::Error as DomainError;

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
    handshake_blocked: tokio::sync::watch::Sender<bool>,
    handshakes_started: tokio::sync::watch::Sender<usize>,
    handshakes_closed: tokio::sync::watch::Sender<usize>,
    pub(super) forward: Arc<super::forward_stub::ForwardStub>,
    pub(super) transcript_dir: Arc<tempfile::TempDir>,
    pub(super) transcript_blocked: tokio::sync::watch::Sender<Option<MessageKind>>,
    pub(super) transcript_rejected: tokio::sync::watch::Sender<Option<MessageKind>>,
    pub(super) transcript_open_calls: Arc<std::sync::atomic::AtomicUsize>,
    pub(super) transcript_append_calls: Arc<std::sync::atomic::AtomicUsize>,
    pub(super) transcript_read_calls: Arc<std::sync::atomic::AtomicUsize>,
    pub(super) transcripts:
        Arc<tokio::sync::OnceCell<remote_exec_host::exec::transcript_store::TranscriptStore>>,
    pub(super) exec_attach_delay: Arc<Mutex<Duration>>,
    pub(super) exec_attach_blocked: tokio::sync::watch::Sender<bool>,
    pub(super) exec_start_delay: Arc<Mutex<Duration>>,
    pub(super) exec_finished: tokio::sync::watch::Sender<bool>,
    pub(super) exec_profile_output_bytes: Arc<std::sync::atomic::AtomicUsize>,
    pub(super) exec_profile_sessions:
        Arc<Mutex<std::collections::HashMap<String, tokio::sync::watch::Sender<bool>>>>,
    pub(super) exec_active: Arc<std::sync::atomic::AtomicBool>,
    pub(super) exec_release_calls: Arc<std::sync::atomic::AtomicUsize>,
    pub(super) exec_release_unavailable_once: Arc<std::sync::atomic::AtomicBool>,
    pub(super) exec_release_blocked: tokio::sync::watch::Sender<bool>,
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
    pub(super) target_supports_transfer: Option<bool>,
    pub(super) exec_write_behavior: Arc<Mutex<ExecWriteBehavior>>,
    pub(super) exec_start_behavior: Arc<Mutex<ExecStartBehavior>>,
    pub(super) exec_start_warnings: Arc<Mutex<Vec<ExecWarning>>>,
    pub(super) exec_start_calls: Arc<Mutex<usize>>,
    pub(super) target_info_calls: Arc<Mutex<usize>>,
    pub(crate) last_exec_write_request: Arc<Mutex<Option<ExecWriteRequest>>>,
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

impl StubDaemonState {
    pub(crate) fn block_handshake(&self, blocked: bool) {
        self.handshake_blocked.send_replace(blocked);
    }

    pub(crate) async fn wait_for_handshakes(&self, count: usize) {
        self.handshakes_started
            .subscribe()
            .wait_for(|started| *started >= count)
            .await
            .unwrap();
    }

    pub(crate) async fn wait_for_closed_handshakes(&self, count: usize) {
        self.handshakes_closed
            .subscribe()
            .wait_for(|closed| *closed >= count)
            .await
            .unwrap();
    }

    pub(crate) fn handshake_counts(&self) -> (usize, usize) {
        (
            *self.handshakes_started.borrow(),
            *self.handshakes_closed.borrow(),
        )
    }

    pub(crate) async fn metadata_calls(&self) -> usize {
        *self.target_info_calls.lock().await
    }

    pub(crate) async fn exec_start_count(&self) -> usize {
        *self.exec_start_calls.lock().await
    }

    pub(crate) async fn set_welcome_identity(&self, identity: &str) {
        *self.welcome_daemon_id.lock().await = identity.to_owned();
    }
}

pub(super) fn stub_daemon_state(
    target: &str,
    exec_write_behavior: ExecWriteBehavior,
    platform: &str,
    supports_pty: bool,
) -> StubDaemonState {
    StubDaemonState {
        handshake_blocked: tokio::sync::watch::channel(false).0,
        handshakes_started: tokio::sync::watch::channel(0).0,
        handshakes_closed: tokio::sync::watch::channel(0).0,
        forward: Arc::new(super::forward_stub::ForwardStub::default()),
        transcript_dir: Arc::new(tempfile::tempdir().unwrap()),
        transcript_blocked: tokio::sync::watch::channel(None).0,
        transcript_rejected: tokio::sync::watch::channel(None).0,
        transcript_open_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        transcript_append_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        transcript_read_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        transcripts: Arc::new(tokio::sync::OnceCell::new()),
        exec_attach_delay: Arc::new(Mutex::new(Duration::ZERO)),
        exec_attach_blocked: tokio::sync::watch::channel(false).0,
        exec_start_delay: Arc::new(Mutex::new(Duration::ZERO)),
        exec_finished: tokio::sync::watch::channel(false).0,
        exec_profile_output_bytes: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        exec_profile_sessions: Arc::new(Mutex::new(std::collections::HashMap::new())),
        exec_active: Arc::new(std::sync::atomic::AtomicBool::new(false)),
        exec_release_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        exec_release_unavailable_once: Arc::new(std::sync::atomic::AtomicBool::new(false)),
        exec_release_blocked: tokio::sync::watch::channel(false).0,
        exec_attach_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        exec_initial_ack_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        exec_terminate_calls: Arc::new(std::sync::atomic::AtomicUsize::new(0)),
        target: target.to_string(),
        welcome_daemon_id: Arc::new(Mutex::new(stub_daemon_id(target))),
        daemon_instance_id: Arc::new(Mutex::new(remote_exec_host::ids::new_instance_id())),
        daemon_session_id: Arc::new(Mutex::new(remote_exec_host::ids::new_exec_session_id())),
        target_hostname: format!("{target}-host"),
        target_platform: platform.to_string(),
        target_arch: "x86_64".to_string(),
        target_supports_pty: supports_pty,
        target_supports_transfer_compression: true,
        target_supports_port_forward: false,
        target_supports_file_tools: true,
        target_supports_transfer: None,
        exec_write_behavior: Arc::new(Mutex::new(exec_write_behavior)),
        exec_start_behavior: Arc::new(Mutex::new(ExecStartBehavior::Success)),
        exec_start_warnings: Arc::new(Mutex::new(Vec::new())),
        exec_start_calls: Arc::new(Mutex::new(0)),
        target_info_calls: Arc::new(Mutex::new(0)),
        last_exec_write_request: Arc::new(Mutex::new(None)),
        last_patch_request: Arc::new(Mutex::new(None)),
        last_file_read_request: Arc::new(Mutex::new(None)),
        last_file_write_request: Arc::new(Mutex::new(None)),
        last_file_edit_request: Arc::new(Mutex::new(None)),
        image_read_response: Arc::new(Mutex::new(StubImageReadResponse::Success(
            ImageReadResponse {
                mime_type: "image/png".into(),
                bytes: remote_exec_proto::id_tlv::value::Binary(vec![0, 0, 0]),
                detail: None,
            },
        ))),
        file_read_response: Arc::new(Mutex::new(StubFileReadResponse::Success(
            remote_exec_proto::rpc::FileReadResponse {
                output: "1: hello\n\n(EOF reached, file has 1 lines)".to_string(),
                lines_returned: 1,
                total_lines: Some(1),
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

pub(crate) fn set_exec_profile_output_bytes(state: &StubDaemonState, bytes: usize) {
    state
        .exec_profile_output_bytes
        .store(bytes, std::sync::atomic::Ordering::Release);
}

pub(super) fn set_transfer_compression_support(state: &mut StubDaemonState, enabled: bool) {
    state.target_supports_transfer_compression = enabled;
}

pub(super) fn set_port_forward_support(state: &mut StubDaemonState, enabled: bool) {
    state.target_supports_port_forward = enabled;
}

pub(super) fn set_file_tool_support(state: &mut StubDaemonState, enabled: bool) {
    state.target_supports_file_tools = enabled;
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

pub(crate) async fn spawn_plain_mux_stub_daemon() -> (std::net::SocketAddr, StubDaemonState) {
    spawn_plain_mux_daemon(ExecWriteBehavior::Success).await
}

pub(crate) async fn spawn_named_plain_mux_stub_daemon(
    target: &str,
) -> (std::net::SocketAddr, StubDaemonState) {
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let state = stub_daemon_state(target, ExecWriteBehavior::Success, "linux", true);
    spawn_named_plain_mux_daemon_on_listener(listener, state.clone()).await;
    (addr, state)
}

pub(super) async fn spawn_plain_mux_retryable_exec_write_daemon()
-> (std::net::SocketAddr, StubDaemonState) {
    spawn_plain_mux_daemon(ExecWriteBehavior::TemporaryFailureOnce).await
}

pub(super) async fn spawn_plain_mux_unknown_session_exec_write_daemon()
-> (std::net::SocketAddr, StubDaemonState) {
    spawn_plain_mux_daemon(ExecWriteBehavior::UnknownSession).await
}

async fn spawn_plain_mux_daemon(
    exec_write_behavior: ExecWriteBehavior,
) -> (std::net::SocketAddr, StubDaemonState) {
    spawn_plain_mux_daemon_with_platform(exec_write_behavior, "linux", true).await
}

pub(super) async fn spawn_plain_mux_daemon_with_platform(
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
    spawn_named_plain_mux_daemon_on_listener(listener, state.clone()).await;
    (addr, state)
}

pub(super) async fn spawn_named_plain_mux_daemon_on_listener(
    listener: tokio::net::TcpListener,
    state: StubDaemonState,
) {
    let task_state = state.clone();
    let server_state = state.clone();
    spawn_stub_task(&task_state, "mux-server", async move {
        loop {
            let (stream, _) = listener.accept().await?;
            remote_exec_util::prevent_socket_inheritance(&stream)?;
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

pub(crate) async fn spawn_plain_mux_stub_on_listener(
    listener: tokio::net::TcpListener,
    state: StubDaemonState,
) {
    spawn_named_plain_mux_daemon_on_listener(listener, state).await;
}

async fn target_info(state: StubDaemonState) -> TargetInfoResponse {
    *state.target_info_calls.lock().await += 1;
    let daemon_instance_id = state.daemon_instance_id.lock().await.clone();

    TargetInfoResponse {
        exec_yield_policy: remote_exec_host::config::YieldTimeConfig::default().into(),
        daemon_id: stub_daemon_id(&state.target),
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
            supports_transfer: state.target_supports_transfer,
        },
        supports_image_read: true,
        supports_transcript_sink: true,
        supports_transfer_compression: state.target_supports_transfer_compression,
    }
}

pub(crate) fn stub_daemon_id(target: &str) -> String {
    uuid::Uuid::new_v5(
        &uuid::Uuid::NAMESPACE_OID,
        format!("remote-exec-test-stub-daemon:{target}").as_bytes(),
    )
    .to_string()
}

async fn patch_apply(
    state: StubDaemonState,
    req: PatchApplyRequest,
) -> Result<PatchApplyResponse, DomainError> {
    *state.last_patch_request.lock().await = Some(req.clone());
    let lines = req.patch.lines().collect::<Vec<_>>();
    if lines.first().copied().map(trim_horizontal) != Some("*** Begin Patch") {
        return Err(DomainError::new(
            RpcErrorCode::PatchFailed,
            "invalid patch header",
        ));
    }
    if lines.last().copied().map(trim_horizontal) != Some("*** End Patch") {
        return Err(DomainError::new(
            RpcErrorCode::PatchFailed,
            "invalid patch footer",
        ));
    }

    let daemon_instance_id = state.daemon_instance_id.lock().await.clone();
    Ok(PatchApplyResponse {
        output: "Success. Updated the following files:\nA hello.txt\n".to_string(),
        daemon_instance_id: Some(daemon_instance_id),
        updated_paths: vec!["A hello.txt".to_string()],
        environment_id: None,
    })
}

fn trim_horizontal(value: &str) -> &str {
    value.trim_matches([' ', '\t'])
}

async fn serve_mux_connection(
    stream: tokio::net::TcpStream,
    state: StubDaemonState,
) -> anyhow::Result<()> {
    let (handle, mut inbound, mut connection_state) =
        remote_exec_mux::start_server(Box::new(stream), yamux::Config::default());
    let Some(mut control) = inbound.recv().await else {
        return Ok(());
    };
    let _hello = remote_exec_mux::read_hello(&mut control).await?;
    state
        .handshakes_started
        .send_modify(|started| *started += 1);
    let mut blocked = state.handshake_blocked.subscribe();
    while *blocked.borrow_and_update() {
        if matches!(
            &*connection_state.borrow(),
            remote_exec_mux::MuxState::Closed(_)
        ) {
            state.handshakes_closed.send_modify(|closed| *closed += 1);
            return Ok(());
        }
        tokio::select! {
            changed = blocked.changed() => changed?,
            changed = connection_state.changed() => {
                if changed.is_err()
                    || matches!(&*connection_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                {
                    state.handshakes_closed.send_modify(|closed| *closed += 1);
                    return Ok(());
                }
            }
        }
    }
    let welcome = stub_welcome(&state).await;
    remote_exec_mux::write_welcome(&mut control, &welcome).await?;
    let (kind, body) = remote_exec_mux::read_frame(&mut control).await?;
    anyhow::ensure!(
        kind == MessageKind::Activate,
        "expected activation after Welcome"
    );
    let activate: remote_exec_proto::wire_contract::Activate =
        message_codec::decode::<msg::Activate>(&body, control.protocol_minor())?;
    anyhow::ensure!(
        activate.connection_id == welcome.connection_id,
        "wrong candidate activation"
    );
    write_message::<msg::Activated>(
        &mut control,
        &remote_exec_proto::wire_contract::Activated {
            connection_id: activate.connection_id,
        },
    )
    .await?;
    tokio::io::AsyncWriteExt::shutdown(&mut control).await?;
    state.forward.connected();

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
                let handle = handle.clone();
                tokio::spawn(async move {
                    if let Err(error) = handle_stub_stream(&mut stream, state, &handle).await {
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
    remote_exec_proto::wire_contract::Welcome {
        protocol_minor: remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
        daemon_id: state.welcome_daemon_id.lock().await.clone(),
        instance_id: remote_exec_proto::wire_contract::InstanceId(parse_instance_id_from_string(
            &daemon_instance_id,
        )),
        connection_id: format!("stub-{}", daemon_instance_id),
        metadata: target_info(state.clone()).await,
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
    handle: &remote_exec_mux::MuxHandle,
) -> anyhow::Result<()> {
    let (kind, body) = remote_exec_mux::read_frame(stream).await?;
    if matches!(
        kind,
        MessageKind::ForwardRegister | MessageKind::ForwardRemove | MessageKind::ForwardDial
    ) {
        return state.forward.handle(stream, handle, kind, &body).await;
    }
    if matches!(
        kind,
        MessageKind::ExecOpen
            | MessageKind::ExecInterruptRequest
            | MessageKind::ExecStop
            | MessageKind::ExecRelease
    ) {
        return stub_daemon_exec::serve(stream, state, kind, &body).await;
    }
    if kind == MessageKind::TranscriptOpen {
        return stub_daemon_exec::transcript(stream, state, &body).await;
    }
    if kind == MessageKind::ExecWriteStart {
        let start = message_codec::decode::<msg::ExecWriteStart>(&body, stream.protocol_minor())?;
        let mut chars = Vec::new();
        loop {
            match remote_exec_mux::read_frame_piece(stream).await {
                Ok(piece) if piece.kind == MessageKind::RawData => chars.extend(piece.body),
                Err(remote_exec_mux::FrameError::Eof) => break,
                _ => anyhow::bail!("invalid stub stdin stream"),
            }
        }
        anyhow::ensure!(chars.len() as u64 == start.content_bytes);
        let request = ExecWriteRequest {
            daemon_session_id: start.daemon_session_id,
            chars: String::from_utf8(chars)?,
            pty_size: start.pty_size,
        };
        write_stub_exec_write_result(stream, stub_daemon_exec::exec_write(state, request).await)
            .await?;
        tokio::io::AsyncWriteExt::shutdown(stream).await?;
        return Ok(());
    }
    if kind == MessageKind::FileWriteStart {
        let start = message_codec::decode::<msg::FileWriteStart>(&body, stream.protocol_minor())?;
        let request = stub_daemon_file::read_file_write(stream, start).await;
        let response = match request {
            Ok(request) => stub_daemon_file::file_write(state, request).await,
            Err(error) => Err(error),
        };
        match response {
            Ok(response) => write_message::<msg::FileWriteResponse>(stream, &response).await?,
            Err(error) => remote_exec_mux::write_error(stream, &error).await?,
        }
        let _ = tokio::io::AsyncWriteExt::shutdown(stream).await;
        return Ok(());
    }
    if kind == MessageKind::FileReadRequest {
        let request =
            message_codec::decode::<msg::FileReadRequest>(&body, stream.protocol_minor())?;
        match stub_daemon_file::file_read(state, request).await {
            Ok(response) => remote_exec_mux::file::write_file_response(stream, response).await?,
            Err(error) => remote_exec_mux::write_error(stream, &error).await?,
        }
        let _ = tokio::io::AsyncWriteExt::shutdown(stream).await;
        return Ok(());
    }
    if kind == MessageKind::ImageReadRequest {
        let request =
            message_codec::decode::<msg::ImageReadRequest>(&body, stream.protocol_minor())?;
        if matches!(
            &*state.image_read_response.lock().await,
            StubImageReadResponse::PartialError(_)
        ) {
            remote_exec_mux::write_frame(stream, MessageKind::RawData, b"uncommitted image bytes")
                .await?;
        }
        match stub_daemon_image::image_read(state, request).await {
            Ok(response) => remote_exec_mux::image::write_image_response(stream, response).await?,
            Err(error) => remote_exec_mux::write_error(stream, &error).await?,
        }
        let _ = tokio::io::AsyncWriteExt::shutdown(stream).await;
        return Ok(());
    }
    let Some(operation) = remote_exec_mux::RpcOperation::from_request_kind(kind) else {
        let error = remote_exec_proto::error::Error::new(
            remote_exec_proto::rpc::RpcErrorCode::BadRequest,
            format!("unexpected request kind {}", kind.name()),
        );
        remote_exec_mux::write_error(stream, &error).await?;
        return Ok(());
    };
    match operation {
        remote_exec_mux::RpcOperation::ExecStop => {
            unreachable!("exec control dispatch handled above")
        }
        remote_exec_mux::RpcOperation::ExecInterrupt => {
            unreachable!("exec control dispatch handled above")
        }
        remote_exec_mux::RpcOperation::PatchApply => {
            let request =
                message_codec::decode::<msg::PatchApplyRequest>(&body, stream.protocol_minor())?;
            write_stub_tlv_result::<remote_exec_proto::generated::messages::rpc::PatchApply>(
                stream,
                patch_apply(state, request).await,
            )
            .await?;
        }
        remote_exec_mux::RpcOperation::FileEdit => {
            let request =
                message_codec::decode::<msg::FileEditRequest>(&body, stream.protocol_minor())?;
            write_stub_tlv_result::<remote_exec_proto::generated::messages::rpc::FileEdit>(
                stream,
                stub_daemon_file::file_edit(state, request).await,
            )
            .await?;
        }
    }
    let _ = tokio::io::AsyncWriteExt::shutdown(stream).await;
    Ok(())
}

async fn write_stub_exec_write_result(
    stream: &mut remote_exec_mux::MuxStream,
    result: Result<stub_daemon_exec::ExecWriteReply, DomainError>,
) -> anyhow::Result<()> {
    match result {
        Ok(stub_daemon_exec::ExecWriteReply::Typed(response)) => {
            write_message::<msg::ExecWriteResponse>(stream, &response).await?
        }
        Ok(stub_daemon_exec::ExecWriteReply::Malformed(body)) => {
            remote_exec_mux::write_frame(stream, MessageKind::ExecWriteResponse, &body).await?
        }
        Err(error) => remote_exec_mux::write_error(stream, &error).await?,
    }
    Ok(())
}

async fn write_stub_tlv_result<R: remote_exec_proto::generated::messages::Rpc>(
    stream: &mut remote_exec_mux::MuxStream,
    result: Result<remote_exec_proto::generated::messages::RpcResponse<R>, DomainError>,
) -> anyhow::Result<()> {
    match result {
        Ok(response) => {
            remote_exec_mux::write_message::<R::ResponseMessage>(stream, &response).await?
        }
        Err(error) => remote_exec_mux::write_error(stream, &error).await?,
    }
    Ok(())
}
