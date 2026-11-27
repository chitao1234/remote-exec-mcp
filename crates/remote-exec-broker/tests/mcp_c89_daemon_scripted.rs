#![cfg(unix)]

//! Scripted reverse-peer checks for C89 request deadlines.
//!
//! ```sh
//! make -C crates/remote-exec-daemon-c89 posix
//! cargo test -p remote-exec-broker --test mcp_c89_daemon_scripted -- --ignored
//! ```

#[path = "support/mod.rs"]
mod support;

use std::path::PathBuf;
use std::process::Stdio;
use std::time::Duration;

use remote_exec_mux::{
    MuxHandle, MuxStream, read_frame, read_welcome, start_client, write_hello, write_message,
};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::handshake::{PREFACE_LEN, prefaced_body, protocol_preface};
use remote_exec_proto::id_tlv::value;
use remote_exec_proto::message_codec;
use remote_exec_proto::reverse::{
    MAX_REVERSE_REGISTRATION_BYTES, ReverseRegistration, ReverseRegistrationAck,
};
use remote_exec_proto::wire_contract::{
    Activate, Activated, ExecCloseCause, ExecControlResponse, ExecOpen, ExecRelease,
    ExecReleaseMode, ExecStartRequest, ExecStop, ExecTakeover, ExecWriteStart, Hello, Welcome,
};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};

const TARGET: &str = "c89-scripted";
const DAEMON_ID: &str = "00000000-0000-4000-8000-0000000000c2";
const REQUEST_TIMEOUT_MS: u64 = 500;

fn daemon_binary() -> PathBuf {
    if let Some(path) = std::env::var_os("REMOTE_EXEC_C89_DAEMON").map(PathBuf::from) {
        assert!(
            path.is_file(),
            "REMOTE_EXEC_C89_DAEMON is not a file: {}",
            path.display()
        );
        return path;
    }
    let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../remote-exec-daemon-c89/build/remote-exec-daemon-c89");
    assert!(
        path.is_file(),
        "build the C89 POSIX daemon with `make -C crates/remote-exec-daemon-c89 posix`: {}",
        path.display()
    );
    path
}

struct ScriptedPeer {
    _tempdir: tempfile::TempDir,
    daemon: tokio::process::Child,
    _control: MuxStream,
    mux: MuxHandle,
}

impl ScriptedPeer {
    async fn spawn() -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").await.expect("listener");
        let addr = listener.local_addr().expect("listener address");
        let tempdir = tempfile::tempdir().expect("tempdir");
        let config = tempdir.path().join("daemon-c89.ini");
        std::fs::write(
            &config,
            format!(
                "target = {TARGET}\nconnection_mode = reverse\nreverse_broker_host = 127.0.0.1\nreverse_broker_port = {}\nreverse_transport = http\nreverse_allow_insecure_http = true\ndaemon_id = {DAEMON_ID}\nrequest_timeout_ms = {REQUEST_TIMEOUT_MS}\nlog_level = info\n",
                addr.port()
            ),
        )
        .expect("write daemon config");

        let mut command = tokio::process::Command::new(daemon_binary());
        command
            .arg("--run")
            .arg(&config)
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .kill_on_drop(true);
        support::apply_quiet_test_logging(&mut command);
        let daemon = command.spawn().expect("spawn C89 daemon");

        let (stream, _) = tokio::time::timeout(Duration::from_secs(5), listener.accept())
            .await
            .expect("daemon did not connect")
            .expect("accept daemon");
        let (mux, _inbound, control) = accept_and_activate(stream)
            .await
            .expect("reverse handshake");
        Self {
            _tempdir: tempdir,
            daemon,
            _control: control,
            mux,
        }
    }

    async fn start_exec(&mut self) -> (MuxStream, String) {
        let mut stream = self.mux.open_stream().await.expect("exec stream");
        write_message::<msg::ExecOpen>(
            &mut stream,
            &ExecOpen::Start(ExecStartRequest {
                cmd: "sleep 30".to_string(),
                workdir: None,
                shell: Some("/bin/sh".to_string()),
                tty: false,
                login: Some(false),
            }),
        )
        .await
        .expect("write ExecOpen");
        let (kind, body) = read_frame(&mut stream).await.expect("read ExecOpened");
        assert_eq!(kind, MessageKind::ExecOpened);
        let opened: ExecControlResponse =
            message_codec::decode::<msg::ExecOpened>(&body, 0).expect("decode ExecOpened");
        (stream, opened.daemon_session_id)
    }

    async fn stop(&mut self, session_id: &str) {
        let mut stream = self.mux.open_stream().await.expect("stop stream");
        write_message::<msg::ExecStop>(
            &mut stream,
            &ExecStop {
                daemon_session_id: session_id.to_string(),
                cause: ExecCloseCause::Stopped,
            },
        )
        .await
        .expect("write ExecStop");
        let (kind, _) = read_frame(&mut stream).await.expect("read ExecStopped");
        assert_eq!(kind, MessageKind::ExecStopped);
    }

    async fn release(&mut self, session_id: &str) {
        let mut stream = self.mux.open_stream().await.expect("release stream");
        write_message::<msg::ExecRelease>(
            &mut stream,
            &ExecRelease {
                daemon_session_id: session_id.to_string(),
                mode: ExecReleaseMode::Abandon(ExecCloseCause::Stopped),
            },
        )
        .await
        .expect("write ExecRelease");
        let (kind, _) = read_frame(&mut stream).await.expect("read ExecReleased");
        assert_eq!(kind, MessageKind::ExecReleased);
    }
}

impl Drop for ScriptedPeer {
    fn drop(&mut self) {
        let _ = self.daemon.start_kill();
    }
}

async fn expect_error_code(stream: &mut MuxStream, expected: &str) {
    let (kind, body) = tokio::time::timeout(Duration::from_secs(3), read_frame(stream))
        .await
        .expect("timed out waiting for an error")
        .expect("read error frame");
    assert_eq!(kind, MessageKind::Error);
    let error = message_codec::decode::<msg::Error>(&body, 0).expect("decode error");
    assert_eq!(error.code, expected);
}

async fn accept_and_activate(
    mut stream: TcpStream,
) -> anyhow::Result<(MuxHandle, tokio::sync::mpsc::Receiver<MuxStream>, MuxStream)> {
    let mut magic = [0u8; PREFACE_LEN];
    stream.read_exact(&mut magic).await?;
    prefaced_body(&magic)?;
    let length = stream.read_u32().await? as usize;
    anyhow::ensure!(length <= MAX_REVERSE_REGISTRATION_BYTES);
    let mut registration = vec![0u8; length];
    stream.read_exact(&mut registration).await?;
    let _: ReverseRegistration = value::decode(&registration, 0)?;
    let ack = value::encode(
        &ReverseRegistrationAck {
            accepted: true,
            message: "accepted".into(),
        },
        0,
    )?;
    stream.write_all(&protocol_preface()).await?;
    stream.write_u32(ack.len() as u32).await?;
    stream.write_all(&ack).await?;
    stream.flush().await?;

    let (mux, inbound, state) = start_client(Box::new(stream), yamux::Config::default());
    let mut control = mux.open_stream().await?;
    write_hello(
        &mut control,
        &Hello {
            min_minor: 0,
            max_minor: 0,
            broker_id: "c89-scripted-broker".to_string(),
        },
    )
    .await?;
    let welcome: Welcome = read_welcome(&mut control).await?;
    let connection_id = welcome.connection_id.clone();
    write_message::<msg::Activate>(
        &mut control,
        &Activate {
            connection_id: connection_id.clone(),
        },
    )
    .await?;
    let (kind, body) = read_frame(&mut control).await?;
    anyhow::ensure!(kind == MessageKind::Activated);
    let activated: Activated = message_codec::decode::<msg::Activated>(&body, 0)?;
    anyhow::ensure!(activated.connection_id == connection_id);
    let _ = state;
    Ok((mux, inbound, control))
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_exec_input_times_out_without_fin() {
    let mut peer = ScriptedPeer::spawn().await;
    let (mut exec, session_id) = peer.start_exec().await;
    write_message::<msg::ExecTakeover>(&mut exec, &ExecTakeover {})
        .await
        .expect("write ExecTakeover");

    let mut input = peer.mux.open_stream().await.expect("input stream");
    write_message::<msg::ExecWriteStart>(
        &mut input,
        &ExecWriteStart {
            daemon_session_id: session_id.clone(),
            content_bytes: 6,
            pty_size: None,
        },
    )
    .await
    .expect("write ExecWriteStart");
    expect_error_code(&mut input, "request_timeout").await;

    peer.stop(&session_id).await;
    peer.release(&session_id).await;
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_exec_open_times_out_without_takeover() {
    let mut peer = ScriptedPeer::spawn().await;
    let (mut exec, _) = peer.start_exec().await;
    expect_error_code(&mut exec, "request_timeout").await;
}
