//! Explicit push-output collection for shell and PTY behavior tests.
#![allow(dead_code, reason = "shared by daemon integration tests")]
use remote_exec_mux::{read_frame, read_response_json, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{
    ExecCompletedResponse, ExecControlResponse, ExecOutputResponse, ExecResponse,
    ExecRunningResponse,
};
use remote_exec_proto::wire_contract::{ExecAck, ExecAttach, ExecExit, ExecOutputChunk, GapInfo};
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

impl super::fixture::DaemonFixture {
    pub async fn exec_and_collect<Req: CollectRequest>(
        &self,
        path: &str,
        body: &Req,
    ) -> ExecResponse {
        let operation = match path {
            "/v1/exec/start" => remote_exec_mux::RpcOperation::ExecStart,
            "/v1/exec/write" => remote_exec_mux::RpcOperation::ExecWrite,
            _ => panic!("unexpected exec operation: {path}"),
        };
        let mux = self.connect_mux().await;
        let mut rpc = mux.write_request(operation, body).await;
        let ack: ExecControlResponse = read_response_json(&mut rpc, operation).await.unwrap();
        let deadline = tokio::time::Instant::now() + Duration::from_millis(body.wait_ms());
        let mut offsets = self.exec_offsets.lock().await;
        let offset = offsets.entry(ack.daemon_session_id.clone()).or_default();
        let mut stream = if operation == remote_exec_mux::RpcOperation::ExecStart {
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
                MessageKind::ReplayInfo => {}
                MessageKind::ExecOutputChunk => {
                    let chunk: ExecOutputChunk = serde_json::from_slice(&body).unwrap();
                    *offset += chunk.text.len() as u64;
                    text.push_str(&chunk.text);
                }
                MessageKind::ExecGap => {
                    let gap: GapInfo = serde_json::from_slice(&body).unwrap();
                    panic!("unexpected output gap in behavior test: {gap:?}");
                }
                MessageKind::ExecExit => {
                    exit = Some(serde_json::from_slice::<ExecExit>(&body).unwrap());
                    break;
                }
                other => panic!(
                    "unexpected exec stream message: {other:?}: {}",
                    String::from_utf8_lossy(&body)
                ),
            }
        }
        write_json(
            &mut stream,
            MessageKind::ExecAck,
            &ExecAck {
                through_offset: *offset,
                terminal: exit.is_some(),
                caller_fetch: true,
            },
        )
        .await
        .unwrap();
        if exit.is_some() {
            let (kind, body) = read_frame(&mut stream).await.unwrap();
            assert_eq!(kind, MessageKind::ExecAck);
            let retired: ExecAck = serde_json::from_slice(&body).unwrap();
            assert!(retired.terminal);
        }
        tokio::io::AsyncWriteExt::shutdown(&mut stream)
            .await
            .unwrap();
        let output = ExecOutputResponse {
            daemon_instance_id: ack.daemon_instance_id,
            running: exit.is_none(),
            chunk_id: None,
            wall_time_seconds: exit
                .as_ref()
                .map_or(0.0, |event| event.wall_time_ms as f64 / 1000.0),
            exit_code: exit.map(|event| event.code),
            original_token_count: Some(text.len().div_ceil(4) as u32),
            output: text,
            warnings: ack.warnings,
        };
        if output.running {
            ExecResponse::Running(ExecRunningResponse {
                daemon_session_id: ack.daemon_session_id,
                output,
            })
        } else {
            ExecResponse::Completed(ExecCompletedResponse { output })
        }
    }
}

/// Confirm that the caller saved the start identity, then wait for the same
/// stream to enter the shared output protocol before detaching or reading it.
pub async fn accept_start(stream: &mut remote_exec_mux::MuxStream) {
    write_json(
        stream,
        MessageKind::ExecAck,
        &ExecAck {
            through_offset: 0,
            terminal: false,
            caller_fetch: false,
        },
    )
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
        MessageKind::ExecAttach,
        &ExecAttach {
            daemon_session_id: id.to_string(),
            from_offset: offset,
        },
    )
    .await
    .unwrap();
    stream
}

pub async fn collect_to_exit(stream: &mut remote_exec_mux::MuxStream) -> (String, ExecExit) {
    let mut output = String::new();
    loop {
        let (kind, body) = read_frame(stream).await.unwrap();
        match kind {
            MessageKind::ReplayInfo => {}
            MessageKind::ExecOutputChunk => output.push_str(
                &serde_json::from_slice::<ExecOutputChunk>(&body)
                    .unwrap()
                    .text,
            ),
            MessageKind::ExecExit => return (output, serde_json::from_slice(&body).unwrap()),
            other => panic!("unexpected exec stream message: {other:?}"),
        }
    }
}
