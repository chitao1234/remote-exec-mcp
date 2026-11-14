#[path = "support/mod.rs"]
mod support;

use std::path::PathBuf;
use std::process::Stdio;

fn cpp_mux_client_binary() -> Option<PathBuf> {
    if let Some(path) = std::env::var_os("REMOTE_EXEC_CPP_MUX_CLIENT").map(PathBuf::from) {
        return path.exists().then_some(path);
    }
    let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../remote-exec-daemon-cpp/build/test_mux_connection");
    path.exists().then_some(path)
}

#[tokio::test]
async fn cpp_mux_client_interops_with_rust_daemon() {
    let Some(client) = cpp_mux_client_binary() else {
        eprintln!(
            "skipping C++ mux client interop: build \
             crates/remote-exec-daemon-cpp with `make test-host-mux-connection` \
             or set REMOTE_EXEC_CPP_MUX_CLIENT"
        );
        return;
    };

    let target = "cpp-mux-interop-rust-daemon";
    let fixture = support::spawn::spawn_daemon(target).await;
    let tcp_echo = support::spawn_tcp_echo_with_summary().await;
    let udp_echo = support::spawn_udp_echo().await;
    let output = tokio::process::Command::new(&client)
        .arg("--client")
        .arg(fixture.addr.to_string())
        .arg(target)
        .arg(tcp_echo.to_string())
        .arg(udp_echo.to_string())
        .stdin(Stdio::null())
        .output()
        .await
        .expect("run C++ mux client");

    assert!(
        output.status.success(),
        "C++ mux client failed:\nstdout:\n{}\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}
