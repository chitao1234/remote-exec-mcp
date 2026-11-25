//! Explicit push-output collection for shell and PTY behavior tests.
#![allow(dead_code, reason = "shared by daemon integration tests")]
use super::rpc_codec::read_reply;
use remote_exec_mux::read_frame;
use remote_exec_mux::write_message;
use remote_exec_proto::generated::{contract::MessageKind, messages::message};
use remote_exec_proto::rpc::{ExecControlResponse, ExecWarning};
pub use remote_exec_proto::rpc::{ExecStartRequest, ExecWriteRequest};
use remote_exec_proto::wire_contract::{
    ExecOpen, ExecOutputChunk, ExecProgress, ExecRelease, ExecReleaseMode, ExecResume,
    ExecTakeover, GapInfo, ProcessExit, SourceOutcome, SourceTerminal,
};
use std::time::Duration;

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
    pub async fn exec_start_and_collect(
        &self,
        request: &ExecStartRequest,
        wait: Duration,
    ) -> CollectedExec {
        let mux = self.connect_mux().await;
        let mut stream = mux
            .write_request::<message::ExecOpen>(&ExecOpen::Start(request.clone()))
            .await;
        let ack = read_reply::<message::ExecOpened>(&mut stream)
            .await
            .unwrap();
        self.collect_exec(&mux, Some(stream), ack, wait).await
    }

    pub async fn exec_write_and_collect(
        &self,
        request: &ExecWriteRequest,
        wait: Duration,
    ) -> CollectedExec {
        let mux = self.connect_mux().await;
        let stream = mux.open_stream().await.unwrap();
        let ack = remote_exec_mux::exec::exec_write(stream, request)
            .await
            .unwrap();
        self.collect_exec(&mux, None, ack, wait).await
    }

    async fn collect_exec(
        &self,
        mux: &super::mux_client::TestMux,
        initial: Option<remote_exec_mux::MuxStream>,
        ack: ExecControlResponse,
        wait: Duration,
    ) -> CollectedExec {
        let deadline = tokio::time::Instant::now() + wait;
        let mut offsets = self.exec_offsets.lock().await;
        let offset = offsets.entry(ack.daemon_session_id.clone()).or_default();
        let mut stream = match initial {
            Some(mut stream) => {
                accept_start(&mut stream).await;
                stream
            }
            None => attach(mux, &ack.daemon_session_id, *offset).await,
        };
        let mut text = String::new();
        let mut exit = None;
        while let Ok(frame) = tokio::time::timeout_at(deadline, read_frame(&mut stream)).await {
            let (kind, body) = frame.unwrap();
            match kind {
                MessageKind::ReplayInfo | MessageKind::ExecOpened => {}
                MessageKind::ExecOutputChunk => {
                    let chunk: ExecOutputChunk =
                        remote_exec_test_support::wire::decode(&body, stream.protocol_minor())
                            .unwrap();
                    *offset += chunk.text.len() as u64;
                    text.push_str(&chunk.text);
                }
                MessageKind::ExecGap => {
                    let gap: GapInfo =
                        remote_exec_test_support::wire::decode(&body, stream.protocol_minor())
                            .unwrap();
                    panic!("unexpected output gap in behavior test: {gap:?}");
                }
                MessageKind::ExecTerminal => {
                    exit = Some(
                        remote_exec_test_support::wire::decode::<SourceTerminal>(
                            &body,
                            stream.protocol_minor(),
                        )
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
                mux,
                &ack.daemon_session_id,
                ExecReleaseMode::Committed(terminal.final_offset),
            )
            .await;
        } else {
            write_message::<message::ExecProgress>(
                &mut stream,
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
    write_message::<message::ExecTakeover>(stream, &ExecTakeover {})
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
    let mut stream = mux.open_stream().await.unwrap();
    write_message::<message::ExecOpen>(
        &mut stream,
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
                &remote_exec_test_support::wire::decode::<ExecOutputChunk>(
                    &body,
                    stream.protocol_minor(),
                )
                .unwrap()
                .text,
            ),
            MessageKind::ExecTerminal => {
                let terminal: SourceTerminal =
                    remote_exec_test_support::wire::decode(&body, stream.protocol_minor()).unwrap();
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
        .write_request::<message::ExecRelease>(&ExecRelease {
            daemon_session_id: id.to_string(),
            mode,
        })
        .await;
    let _: remote_exec_proto::wire_contract::ExecReleased =
        read_reply::<message::ExecReleased>(&mut stream)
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
pub struct TestBackgroundProcess(u32);

#[cfg(target_os = "linux")]
impl TestBackgroundProcess {
    pub fn from_pid(pid: u32) -> Self {
        Self(pid)
    }

    pub async fn observe(stream: &mut remote_exec_mux::MuxStream) -> Self {
        let mut text = String::new();
        tokio::time::timeout(Duration::from_secs(3), async {
            loop {
                let (kind, body) = read_frame(stream).await.unwrap();
                match kind {
                    MessageKind::ExecOutputChunk => text.push_str(
                        &remote_exec_test_support::wire::decode::<ExecOutputChunk>(
                            &body,
                            stream.protocol_minor(),
                        )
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
            "test background process must remain alive"
        );
    }
}

#[cfg(target_os = "linux")]
impl Drop for TestBackgroundProcess {
    fn drop(&mut self) {
        let _ = std::process::Command::new("kill")
            .args(["-KILL", &self.0.to_string()])
            .status();
    }
}
