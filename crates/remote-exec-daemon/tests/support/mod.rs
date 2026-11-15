#[cfg(feature = "tls")]
mod certs;
pub mod exec;
pub mod fixture;
pub mod mux_client;
pub mod spawn;

use std::net::SocketAddr;
use std::path::Path;

use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, UdpSocket};

#[allow(
    unused_imports,
    reason = "Different daemon integration tests use different shared helper subsets"
)]
use encoding_rs::Encoding;

#[allow(
    unused_imports,
    reason = "Different daemon integration tests use different shared helper subsets"
)]
pub mod test_helpers {
    pub use remote_exec_test_support::test_helpers::*;
}

#[cfg(windows)]
#[allow(
    unused_imports,
    reason = "Different daemon integration tests use different shared helper subsets"
)]
pub(crate) use remote_exec_test_support::test_helpers::windows_drive_prefix_and_rest;

#[cfg(windows)]
#[allow(
    unused_imports,
    reason = "Different daemon integration tests use different shared helper subsets"
)]
pub(crate) use remote_exec_test_support::test_helpers::msys_style_path;

/// Spawns a TCP echo server on an ephemeral port.
#[allow(dead_code, reason = "Shared across daemon integration test crates")]
pub async fn spawn_tcp_echo() -> SocketAddr {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    tokio::spawn(async move {
        loop {
            let Ok((mut socket, _)) = listener.accept().await else {
                break;
            };
            tokio::spawn(async move {
                let mut buffer = [0u8; 1024];
                loop {
                    let Ok(length) = socket.read(&mut buffer).await else {
                        break;
                    };
                    if length == 0 {
                        break;
                    }
                    if socket.write_all(&buffer[..length]).await.is_err() {
                        break;
                    }
                }
            });
        }
    });
    addr
}

/// Spawns a TCP echo server that writes `bye:<total>` after the peer half-closes.
#[allow(dead_code, reason = "Shared across daemon integration test crates")]
pub async fn spawn_tcp_echo_with_summary() -> SocketAddr {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    tokio::spawn(async move {
        loop {
            let Ok((mut socket, _)) = listener.accept().await else {
                break;
            };
            tokio::spawn(async move {
                let mut total = 0usize;
                let mut buffer = [0u8; 1024];
                loop {
                    let Ok(length) = socket.read(&mut buffer).await else {
                        return;
                    };
                    if length == 0 {
                        break;
                    }
                    total += length;
                    if socket.write_all(&buffer[..length]).await.is_err() {
                        return;
                    }
                }
                let summary = format!("bye:{total}");
                let _ = socket.write_all(summary.as_bytes()).await;
            });
        }
    });
    addr
}

/// Spawns a UDP echo server on an ephemeral port.
#[allow(dead_code, reason = "Shared across daemon integration test crates")]
pub async fn spawn_udp_echo() -> SocketAddr {
    let socket = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let addr = socket.local_addr().unwrap();
    tokio::spawn(async move {
        let mut buffer = [0u8; 65_536];
        loop {
            let Ok((length, peer)) = socket.recv_from(&mut buffer).await else {
                break;
            };
            if socket.send_to(&buffer[..length], peer).await.is_err() {
                break;
            }
        }
    });
    addr
}

#[allow(
    dead_code,
    reason = "Shared across multiple daemon integration test crates"
)]
pub const ENCODING_AUTODETECT_CONFIG: &str =
    "experimental_apply_patch_target_encoding_autodetect = true";

#[allow(
    dead_code,
    reason = "Shared across multiple daemon integration test crates"
)]
pub fn encoded_bytes(encoding: &'static Encoding, text: &str) -> Vec<u8> {
    let (encoded, _, had_errors) = encoding.encode(text);
    assert!(
        !had_errors,
        "test text should encode as {}",
        encoding.name()
    );
    encoded.into_owned()
}

/// Renders a `[sandbox.<section>]` config fragment allowing `allow` (and
/// optionally denying `deny`).
#[allow(
    dead_code,
    reason = "Shared across multiple daemon integration test crates"
)]
pub fn sandbox_allow_config(section: &str, allow: &Path, deny: Option<&Path>) -> String {
    let allow = toml::Value::Array(vec![toml::Value::String(allow.display().to_string())]);
    let mut config = format!("[sandbox.{section}]\nallow = {allow}\n");
    if let Some(deny) = deny {
        let deny = toml::Value::Array(vec![toml::Value::String(deny.display().to_string())]);
        config.push_str(&format!("deny = {deny}\n"));
    }
    config
}

#[cfg(unix)]
#[allow(
    dead_code,
    reason = "Shared across permission-sensitive daemon integration tests"
)]
pub fn running_as_root() -> bool {
    std::process::Command::new("id")
        .arg("-u")
        .output()
        .is_ok_and(|output| {
            output.status.success() && String::from_utf8_lossy(&output.stdout).trim() == "0"
        })
}

#[cfg(windows)]
#[allow(
    dead_code,
    reason = "Shared across multiple Windows integration test crates"
)]
pub(crate) fn cygwin_style_path(path: &std::path::Path) -> String {
    let (drive, rest) = windows_drive_prefix_and_rest(path);
    if rest.is_empty() {
        format!("/cygdrive/{}", drive.to_ascii_lowercase())
    } else {
        format!("/cygdrive/{}/{}", drive.to_ascii_lowercase(), rest)
    }
}

#[cfg(windows)]
#[allow(
    dead_code,
    reason = "Shared across multiple Windows integration test crates"
)]
pub(crate) fn posix_root_relative_path(root: &std::path::Path, path: &std::path::Path) -> String {
    let relative = path.strip_prefix(root).unwrap_or_else(|_| {
        panic!(
            "expected `{}` to be within synthetic posix root `{}`",
            path.display(),
            root.display()
        )
    });
    let text = relative.display().to_string().replace('\\', "/");
    if text.is_empty() {
        "/".to_string()
    } else {
        format!("/{}", text.trim_start_matches('/'))
    }
}
