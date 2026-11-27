use std::path::Path;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use remote_exec_mux::{MuxStream, read_frame, write_message};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec::decode;
use remote_exec_proto::rpc::ExecStartRequest;
use remote_exec_proto::wire_contract::{
    ExecOpen, ExecProgress, ExecReleaseMode, ProcessExit, SourceOutcome,
};
use serde_json::{Value, json};

use crate::support::{exec, mux_client, rpc_codec};

const PHASE_HOLD: Duration = Duration::from_millis(500);
const PATTERN: &[u8] = b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";

fn now_ns() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap()
        .as_nanos() as u64
}

async fn collect(
    mut stream: MuxStream,
    index: usize,
    expected_len: usize,
    start: Instant,
) -> Value {
    let mut offset = 0;
    let mut digest = 0xcbf29ce484222325u64;
    let mut first_received = None;
    loop {
        let (kind, body) = read_frame(&mut stream).await.unwrap();
        let minor = stream.protocol_minor();
        match kind {
            MessageKind::ExecOutputChunk => {
                first_received.get_or_insert_with(now_ns);
                let output = decode::<msg::ExecOutputChunk>(&body, minor).unwrap();
                assert_eq!(output.from_offset, offset as u64);
                for byte in output.text.bytes() {
                    assert_eq!(byte, PATTERN[(index + offset) % PATTERN.len()]);
                    digest = (digest ^ u64::from(byte)).wrapping_mul(0x100000001b3);
                    offset += 1;
                }
                assert!(offset <= expected_len);
                if offset < expected_len {
                    write_message::<msg::ExecProgress>(
                        &mut stream,
                        &ExecProgress {
                            through_offset: offset as u64,
                        },
                    )
                    .await
                    .unwrap();
                }
            }
            MessageKind::ExecTerminal => {
                let terminal = decode::<msg::ExecTerminal>(&body, minor).unwrap();
                assert_eq!(
                    terminal.outcome,
                    SourceOutcome::Exited(ProcessExit::Code(0))
                );
                assert_eq!(terminal.final_offset, expected_len as u64);
                assert_eq!(offset, expected_len);
                return json!({
                    "index": index,
                    "bytes": offset,
                    "fnv1a64": format!("{digest:016x}"),
                    "exit_code": 0,
                    "first_received_ns": first_received.unwrap(),
                    "terminal_elapsed_ms": start.elapsed().as_secs_f64() * 1000.0,
                });
            }
            other => panic!("unexpected exec message for session {index}: {other:?}"),
        }
    }
}

#[tokio::test]
#[ignore = "run through scripts/profile_cpp_memory.py"]
async fn cpp_daemon_profile_load() {
    let directory = std::env::var_os("REMOTE_EXEC_CPP_PROFILE_DIR").unwrap();
    let directory = Path::new(&directory);
    let address = std::fs::read_to_string(directory.join("bound-address")).unwrap();
    let sessions = super::profile_setting("REMOTE_EXEC_MEMORY_PROFILE_COMMANDS", 8);
    let output_bytes = super::profile_setting("REMOTE_EXEC_MEMORY_PROFILE_OUTPUT_BYTES", 1966080);
    let interval_ms = super::profile_setting("REMOTE_EXEC_CPP_PROFILE_INTERVAL_MS", 250);
    let cpu_ms = super::profile_setting("REMOTE_EXEC_CPP_PROFILE_CPU_MS_PER_SECOND", 250);
    let mux = mux_client::connect(address.trim().parse().unwrap(), super::PROFILE_BROKER_ID).await;

    let connected_idle = now_ns();
    tokio::time::sleep(PHASE_HOLD).await;
    let start_one = |index| {
        let mux = &mux;
        async move {
            // The shell stays in the daemon's work directory. Keep instrumentation
            // out of the workload process and avoid passing paths through the shell.
            let cmd = format!(
                "exec env -u LD_PRELOAD -u DUMP_HEAPTRACK_OUTPUT python3 worker.py {index} {output_bytes} {interval_ms} {cpu_ms}"
            );
            let mut stream = mux
                .write_request::<msg::ExecOpen>(&ExecOpen::Start(ExecStartRequest {
                    cmd,
                    workdir: None,
                    shell: Some("/bin/sh".into()),
                    tty: false,
                    login: Some(false),
                }))
                .await;
            let response = rpc_codec::read_reply::<msg::ExecOpened>(&mut stream)
                .await
                .unwrap();
            exec::accept_start(&mut stream).await;
            (stream, response.daemon_session_id)
        }
    };
    let started = futures_util::future::join_all((0..sessions).map(start_one)).await;
    let sessions_open = now_ns();
    tokio::time::sleep(PHASE_HOLD).await;

    let gate_opened = now_ns();
    let start = Instant::now();
    std::fs::write(directory.join("start"), b"start").unwrap();
    let (streams, ids): (Vec<_>, Vec<_>) = started.into_iter().unzip();
    let results = futures_util::future::join_all(
        streams
            .into_iter()
            .enumerate()
            .map(|(index, stream)| collect(stream, index, output_bytes, start)),
    )
    .await;
    let elapsed_ms = start.elapsed().as_secs_f64() * 1000.0;
    let all_terminal = now_ns();
    tokio::time::sleep(PHASE_HOLD).await;

    futures_util::future::join_all(
        ids.iter()
            .map(|id| exec::release(&mux, id, ExecReleaseMode::Committed(output_bytes as u64))),
    )
    .await;
    let all_released = now_ns();
    tokio::time::sleep(PHASE_HOLD).await;
    let finished = now_ns();
    println!(
        "CPP_PROFILE_RESULT {}",
        json!({
            "phases_ns": {
                "connected_idle": connected_idle,
                "sessions_open": sessions_open,
                "gate_opened": gate_opened,
                "all_terminal": all_terminal,
                "all_released": all_released,
                "finished": finished,
            },
            "elapsed_ms": elapsed_ms,
            "sessions": results,
        })
    );
}
