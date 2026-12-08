#![cfg(unix)]

//! Interop between the C89 yamux implementation and the Rust `remote-exec-mux`
//! wrapper. Both sides exchange the same envelope-framed RawData message.
//!
//! These tests are ignored by default because they need the POSIX C peer:
//!
//! ```sh
//! make -C crates/remote-exec-daemon-c89 test-yamux-peer
//! cargo test -p remote-exec-daemon --test yamux_c89_interop -- --ignored
//! ```

use std::path::PathBuf;
use std::process::Stdio;
use std::time::Duration;

use remote_exec_mux::FrameWrite;
use remote_exec_mux::frame::{flush_frame, read_frame};
use remote_exec_mux::{start_client, start_server};
use remote_exec_proto::generated::contract::MessageKind;
use tokio::net::{TcpListener, TcpStream};
use tokio::process::Command;

const IO_TIMEOUT: Duration = Duration::from_secs(10);

fn peer_binary() -> PathBuf {
    if let Some(path) = std::env::var_os("REMOTE_EXEC_C89_YAMUX_PEER").map(PathBuf::from) {
        assert!(
            path.is_file(),
            "REMOTE_EXEC_C89_YAMUX_PEER is not a file: {}",
            path.display()
        );
        return path;
    }
    let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../remote-exec-daemon-c89/build/posix/bin/test-yamux-peer");
    assert!(
        path.is_file(),
        "build the C yamux peer with `make -C crates/remote-exec-daemon-c89 test-yamux-peer`: {}",
        path.display()
    );
    path
}

async fn spawn_peer(mode: &str, address: &str) -> tokio::process::Child {
    Command::new(peer_binary())
        .arg(mode)
        .arg(address)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .kill_on_drop(true)
        .spawn()
        .expect("spawn C yamux peer")
}

async fn wait_peer(child: tokio::process::Child) {
    let output = tokio::time::timeout(IO_TIMEOUT, child.wait_with_output())
        .await
        .expect("C yamux peer did not exit")
        .expect("wait for C yamux peer");
    assert!(
        output.status.success(),
        "C yamux peer failed:\nstdout:\n{}\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

#[tokio::test]
#[ignore = "requires the built C yamux peer (make test-yamux-peer)"]
async fn rust_server_accepts_c89_client() {
    let listener = TcpListener::bind("127.0.0.1:0").await.expect("bind");
    let address = listener.local_addr().expect("local addr");
    let child = spawn_peer("client", &address.to_string()).await;

    let (socket, _) = tokio::time::timeout(IO_TIMEOUT, listener.accept())
        .await
        .expect("accept timed out")
        .expect("accept");
    let (handle, mut inbound, _state) = start_server(Box::new(socket), yamux::Config::default());
    let mut stream = tokio::time::timeout(IO_TIMEOUT, inbound.recv())
        .await
        .expect("inbound stream timed out")
        .expect("inbound stream closed");

    let (kind, body) = tokio::time::timeout(IO_TIMEOUT, read_frame(&mut stream))
        .await
        .expect("read timed out")
        .expect("read hello");
    assert_eq!(kind, MessageKind::RawData);
    assert_eq!(body, b"hello");
    stream
        .enqueue_frame(MessageKind::RawData, b"world")
        .expect("enqueue world");
    tokio::time::timeout(IO_TIMEOUT, flush_frame(&mut stream))
        .await
        .expect("flush timed out")
        .expect("flush world");

    wait_peer(child).await;
    handle.close();
}

#[tokio::test]
#[ignore = "requires the built C yamux peer (make test-yamux-peer)"]
async fn rust_client_accepts_c89_server() {
    let reservation = TcpListener::bind("127.0.0.1:0")
        .await
        .expect("reserve port");
    let port = reservation.local_addr().expect("local addr").port();
    drop(reservation);

    let child = spawn_peer("server", &port.to_string()).await;
    let mut socket = None;
    for _ in 0..100 {
        match TcpStream::connect(("127.0.0.1", port)).await {
            Ok(connected) => {
                socket = Some(connected);
                break;
            }
            Err(_) => tokio::time::sleep(Duration::from_millis(20)).await,
        }
    }
    let socket = socket.expect("connect to C yamux server");
    let (handle, _inbound, _state) = start_client(Box::new(socket), yamux::Config::default());
    let mut stream = tokio::time::timeout(IO_TIMEOUT, handle.open_stream())
        .await
        .expect("open stream timed out")
        .expect("open stream");
    stream
        .enqueue_frame(MessageKind::RawData, b"hello")
        .expect("enqueue hello");
    tokio::time::timeout(IO_TIMEOUT, flush_frame(&mut stream))
        .await
        .expect("flush timed out")
        .expect("flush hello");
    let (kind, body) = tokio::time::timeout(IO_TIMEOUT, read_frame(&mut stream))
        .await
        .expect("read timed out")
        .expect("read world");
    assert_eq!(kind, MessageKind::RawData);
    assert_eq!(body, b"world");
    handle.close();

    wait_peer(child).await;
}
