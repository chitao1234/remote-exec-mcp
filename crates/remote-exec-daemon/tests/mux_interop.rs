#![cfg(unix)]

#[path = "support/mod.rs"]
mod support;

use std::path::PathBuf;
use std::process::Stdio;

fn cpp_mux_client_binary() -> PathBuf {
    if let Some(path) = std::env::var_os("REMOTE_EXEC_CPP_MUX_CLIENT").map(PathBuf::from) {
        assert!(
            path.is_file(),
            "REMOTE_EXEC_CPP_MUX_CLIENT is not a file: {}",
            path.display()
        );
        return path;
    }
    let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../remote-exec-daemon-cpp/build/test_mux_connection");
    assert!(
        path.is_file(),
        "build the POSIX C++ mux client with make test-host-mux-connection or set REMOTE_EXEC_CPP_MUX_CLIENT: {}",
        path.display()
    );
    path
}

#[tokio::test]
#[ignore = "requires the built POSIX C++ mux client; run this target with --ignored"]
async fn cpp_mux_client_interops_with_rust_daemon() {
    let client = cpp_mux_client_binary();

    let target = "cpp-mux-interop-rust-daemon";
    let daemon_id = support::spawn::test_daemon_id(target);
    let fixture = support::spawn::spawn_daemon(target).await;
    let tcp_echo = support::spawn_tcp_echo_with_summary().await;
    let udp_echo = support::spawn_udp_echo().await;
    let output = tokio::time::timeout(
        std::time::Duration::from_secs(30),
        tokio::process::Command::new(&client)
            .arg("--client")
            .arg(fixture.addr.to_string())
            .arg(target)
            .arg(&daemon_id)
            .arg(tcp_echo.to_string())
            .arg(udp_echo.to_string())
            .stdin(Stdio::null())
            .kill_on_drop(true)
            .output(),
    )
    .await
    .expect("C++ mux client did not finish within its scenario deadline")
    .expect("run C++ mux client");

    assert!(
        output.status.success(),
        "C++ mux client failed:\nstdout:\n{}\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}
