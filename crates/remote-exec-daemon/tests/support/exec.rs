//! Explicit push-output collection for shell and PTY behavior tests.
#![allow(dead_code, reason = "shared by daemon integration tests")]
use super::rpc_codec::read_response_json;
use remote_exec_mux::read_frame;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ExecControlResponse, ExecWarning};
use remote_exec_proto::wire_contract::{
    ExecOpen, ExecOutputChunk, ExecProgress, ExecRelease, ExecReleaseMode, ExecResume,
    ExecTakeover, GapInfo, ProcessExit, SourceOutcome, SourceTerminal,
};
use remote_exec_test_support::wire_fixture::write_json;
use serde::Serialize;
use std::time::Duration;

#[derive(Serialize)]
pub struct ExecStartRequest {
    pub cmd: String,
    pub workdir: Option<String>,
    pub shell: Option<String>,
    pub tty: bool,
    pub login: Option<bool>,
    #[serde(skip)]
    pub collect_wait_ms: Option<u64>,
}
#[derive(Serialize)]
pub struct ExecWriteRequest {
    pub daemon_session_id: String,
    pub chars: String,
    pub pty_size: Option<remote_exec_proto::rpc::ExecPtySize>,
    #[serde(skip)]
    pub collect_wait_ms: Option<u64>,
}

pub trait CollectRequest: Serialize {
    fn wait_ms(&self) -> u64;
}
impl CollectRequest for ExecStartRequest {
    fn wait_ms(&self) -> u64 {
        self.collect_wait_ms.unwrap_or(250)
    }
}
impl CollectRequest for ExecWriteRequest {
    fn wait_ms(&self) -> u64 {
        self.collect_wait_ms.unwrap_or(250)
    }
}

/// Captured push output for daemon behavior assertions; never serialized.
#[derive(Debug)]
pub struct CollectedExec {
    pub output: String,
    pub exit_code: Option<i32>,
    pub original_token_count: Option<u32>,
    pub warnings: Vec<ExecWarning>,
    session_id: Option<String>,
}

impl CollectedExec {
    pub fn running(&self) -> bool {
        self.session_id.is_some()
    }
    pub fn daemon_session_id(&self) -> Option<&str> {
        self.session_id.as_deref()
    }
}

impl super::fixture::DaemonFixture {
    pub async fn exec_and_collect<Req: CollectRequest>(
        &self,
        path: &str,
        body: &Req,
    ) -> CollectedExec {
        let operation = match path {
            "/v1/exec/start" => remote_exec_mux::RpcOperation::ExecOpen,
            "/v1/exec/write" => remote_exec_mux::RpcOperation::ExecWrite,
            _ => panic!("unexpected exec operation: {path}"),
        };
        let mux = self.connect_mux().await;
        let mut rpc = if operation == remote_exec_mux::RpcOperation::ExecOpen {
            let start = serde_json::from_value(serde_json::to_value(body).unwrap()).unwrap();
            mux.write_request(operation, &ExecOpen::Start(start)).await
        } else {
            mux.write_request(operation, body).await
        };
        let ack: ExecControlResponse = read_response_json(&mut rpc, operation).await.unwrap();
        let deadline = tokio::time::Instant::now() + Duration::from_millis(body.wait_ms());
        let mut offsets = self.exec_offsets.lock().await;
        let offset = offsets.entry(ack.daemon_session_id.clone()).or_default();
        let mut stream = if operation == remote_exec_mux::RpcOperation::ExecOpen {
            accept_start(&mut rpc).await;
            rpc
        } else {
            attach(&mux, &ack.daemon_session_id, *offset).await
        };
        let mut text = String::new();
        let mut exit = None;
        while let Ok(frame) = tokio::time::timeout_at(deadline, read_frame(&mut stream)).await {
            let (kind, body) = frame.unwrap();
            match kind {
                MessageKind::ReplayInfo | MessageKind::ExecOpened => {}
                MessageKind::ExecOutputChunk => {
                    let chunk: ExecOutputChunk =
                        remote_exec_test_support::wire_fixture::decode(&body).unwrap();
                    *offset += chunk.text.len() as u64;
                    text.push_str(&chunk.text);
                }
                MessageKind::ExecGap => {
                    let gap: GapInfo =
                        remote_exec_test_support::wire_fixture::decode(&body).unwrap();
                    panic!("unexpected output gap in behavior test: {gap:?}");
                }
                MessageKind::ExecTerminal => {
                    exit = Some(
                        remote_exec_test_support::wire_fixture::decode::<SourceTerminal>(&body)
                            .unwrap(),
                    );
                    break;
                }
                other => panic!(
                    "unexpected exec stream message: {other:?}: {}",
                    String::from_utf8_lossy(&body)
                ),
            }
        }
        if let Some(terminal) = &exit {
            release(
                &mux,
                &ack.daemon_session_id,
                ExecReleaseMode::Committed(terminal.final_offset),
            )
            .await;
        } else {
            write_json(
                &mut stream,
                MessageKind::ExecProgress,
                &ExecProgress {
                    through_offset: *offset,
                },
            )
            .await
            .unwrap();
        }
        tokio::io::AsyncWriteExt::shutdown(&mut stream)
            .await
            .unwrap();
        CollectedExec {
            original_token_count: Some(text.len().div_ceil(4) as u32),
            output: text,
            exit_code: exit.as_ref().and_then(|event| match event.outcome {
                SourceOutcome::Exited(ProcessExit::Code(code)) => Some(code),
                _ => None,
            }),
            warnings: ack.warnings,
            session_id: exit.is_none().then_some(ack.daemon_session_id),
        }
    }
}

/// Confirm that the caller saved the start identity, then wait for the same
/// stream to enter the shared output protocol before detaching or reading it.
pub async fn accept_start(stream: &mut remote_exec_mux::MuxStream) {
    write_json(stream, MessageKind::ExecTakeover, &ExecTakeover {})
        .await
        .unwrap();
    let (kind, _) = read_frame(stream).await.unwrap();
    assert_eq!(kind, MessageKind::ReplayInfo);
}

pub async fn attach(
    mux: &super::mux_client::TestMux,
    id: &str,
    offset: u64,
) -> remote_exec_mux::MuxStream {
    let mut stream = mux.client.open_stream().await.unwrap();
    write_json(
        &mut stream,
        MessageKind::ExecOpen,
        &ExecOpen::Resume(ExecResume {
            daemon_session_id: id.to_string(),
            from_offset: offset,
        }),
    )
    .await
    .unwrap();
    stream
}

pub async fn collect_to_exit(stream: &mut remote_exec_mux::MuxStream) -> (String, ObservedExit) {
    let mut output = String::new();
    loop {
        let (kind, body) = read_frame(stream).await.unwrap();
        match kind {
            MessageKind::ReplayInfo | MessageKind::ExecOpened => {}
            MessageKind::ExecOutputChunk => output.push_str(
                &remote_exec_test_support::wire_fixture::decode::<ExecOutputChunk>(&body)
                    .unwrap()
                    .text,
            ),
            MessageKind::ExecTerminal => {
                let terminal: SourceTerminal =
                    remote_exec_test_support::wire_fixture::decode(&body).unwrap();
                let (code, signal) = match terminal.outcome {
                    SourceOutcome::Exited(ProcessExit::Code(code)) => (code, None),
                    SourceOutcome::Exited(ProcessExit::Signal(signal)) => (0, Some(signal)),
                    other => panic!("unexpected terminal: {other:?}"),
                };
                return (
                    output,
                    ObservedExit {
                        code,
                        signal,
                        final_offset: terminal.final_offset,
                    },
                );
            }
            other => panic!("unexpected exec stream message: {other:?}"),
        }
    }
}

#[derive(Debug)]
pub struct ObservedExit {
    pub code: i32,
    pub signal: Option<i32>,
    pub final_offset: u64,
}

pub async fn release(mux: &super::mux_client::TestMux, id: &str, mode: ExecReleaseMode) {
    let mut stream = mux
        .write_request(
            remote_exec_mux::RpcOperation::ExecRelease,
            &ExecRelease {
                daemon_session_id: id.to_string(),
                mode,
            },
        )
        .await;
    let _: remote_exec_proto::wire_contract::ExecReleased =
        read_response_json(&mut stream, remote_exec_mux::RpcOperation::ExecRelease)
            .await
            .unwrap();
}

/// The escaped session keeps the output pipe open after its leader exits and
/// survives normal process-group cleanup. Its bounded lifetime also protects a
/// failed test before the readiness message can be collected.
#[cfg(target_os = "linux")]
pub const ESCAPED_PIPE_WRITER: &str =
    "setsid sh -c 'trap \"\" HUP TERM; printf \"escaped:%s\\n\" \"$$\"; exec sleep 30' &";

#[cfg(target_os = "linux")]
pub struct EscapedPipeWriter(u32);

#[cfg(target_os = "linux")]
impl EscapedPipeWriter {
    pub async fn observe(stream: &mut remote_exec_mux::MuxStream) -> Self {
        let mut text = String::new();
        tokio::time::timeout(Duration::from_secs(3), async {
            loop {
                let (kind, body) = read_frame(stream).await.unwrap();
                match kind {
                    MessageKind::ExecOutputChunk => text.push_str(
                        &remote_exec_test_support::wire_fixture::decode::<ExecOutputChunk>(&body)
                            .unwrap()
                            .text,
                    ),
                    MessageKind::ExecOpened | MessageKind::ReplayInfo => {}
                    other => panic!("escaped writer did not become ready: {other:?}"),
                }
                if let Some(pid) = text
                    .split_inclusive('\n')
                    .filter_map(|line| line.strip_suffix('\n'))
                    .find_map(|line| line.strip_prefix("escaped:"))
                {
                    return Self(pid.parse().unwrap());
                }
            }
        })
        .await
        .expect("escaped writer must report its own PID")
    }

    pub fn assert_alive(&self) {
        assert!(
            std::process::Command::new("kill")
                .args(["-0", &self.0.to_string()])
                .status()
                .unwrap()
                .success(),
            "escaped writer must still own the pipe"
        );
    }
}

#[cfg(target_os = "linux")]
impl Drop for EscapedPipeWriter {
    fn drop(&mut self) {
        let _ = std::process::Command::new("kill")
            .args(["-KILL", &self.0.to_string()])
            .status();
    }
}
