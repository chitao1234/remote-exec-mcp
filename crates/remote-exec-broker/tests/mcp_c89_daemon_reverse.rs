#![cfg(unix)]

//! Reverse-mode health check for the C89 daemon.
//!
//! ```sh
//! make -C crates/remote-exec-daemon-c89 posix
//! cargo test -p remote-exec-broker --test mcp_c89_daemon_reverse -- --ignored
//! ```

#[path = "support/mod.rs"]
mod support;

use std::path::PathBuf;
use std::process::Stdio;
use std::time::Duration;

use serde_json::json;

const TARGET: &str = "c89-target";
const DAEMON_ID: &str = "00000000-0000-4000-8000-0000000000c1";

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

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_reverse_target_becomes_healthy() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let broker_config = tempdir.path().join("broker.toml");
    let broker_state = tempdir.path().join("broker-state");
    std::fs::write(
        &broker_config,
        format!(
            "state_dir = \"{}\"\n\n[targets.\"{TARGET}\"]\nbase_url = \"reverse://\"\nexpected_daemon_name = \"{TARGET}\"\n\n[reverse]\nlisten = \"127.0.0.1:0\"\ntransport = \"http\"\nallow_insecure_http = true\n",
            broker_state.display()
        ),
    )
    .expect("write broker config");

    let broker = support::broker_process::BrokerProcess::spawn(
        &broker_config,
        &tempdir.path().join("broker.log"),
    )
    .await;
    let reverse_addr = broker.reverse_addr();

    let daemon_config = tempdir.path().join("daemon-c89.ini");
    std::fs::write(
        &daemon_config,
        format!(
            "target = {TARGET}\nconnection_mode = reverse\nreverse_broker_host = 127.0.0.1\nreverse_broker_port = {}\nreverse_transport = http\nreverse_allow_insecure_http = true\ndaemon_id = {DAEMON_ID}\nlog_level = info\n",
            reverse_addr.port()
        ),
    )
    .expect("write daemon config");

    let mut command = tokio::process::Command::new(daemon_binary());
    command
        .arg("--run")
        .arg(&daemon_config)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .kill_on_drop(true);
    support::apply_quiet_test_logging(&mut command);
    let mut daemon = command.spawn().expect("spawn C89 daemon");

    let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
    loop {
        let result = broker
            .call_tool("list_targets", &json!({}))
            .await
            .expect("list_targets");
        assert!(!result.is_error, "{}", result.text_output());
        let healthy = result.structured_content["targets"]
            .as_array()
            .expect("targets array")
            .iter()
            .any(|target| target["name"] == TARGET && target["healthy"] == true);
        if healthy {
            break;
        }
        assert!(
            tokio::time::Instant::now() < deadline,
            "C89 reverse target did not become healthy:\n{}",
            broker.logs()
        );
        tokio::time::sleep(Duration::from_millis(50)).await;
    }

    let _ = daemon.start_kill();
    let _ = daemon.wait().await;
}
