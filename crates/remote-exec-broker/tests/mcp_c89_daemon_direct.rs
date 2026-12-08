#![cfg(unix)]
#![allow(dead_code, unused_imports)]

//! C89 daemon direct-mode transfer integration.
//!
//! ```sh
//! make -C crates/remote-exec-daemon-c89 posix
//! cargo test -p remote-exec-broker --test mcp_c89_daemon_direct -- --ignored
//! ```

#[path = "multi_target/support.rs"]
mod support;

use std::path::PathBuf;
use std::process::Stdio;
use std::time::Duration;

use serde_json::{Value, json};
use support::shared::broker_process::BrokerProcess;

const TARGET: &str = "c89-direct";
const DAEMON_ID: &str = "00000000-0000-4000-8000-0000000000c3";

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
        .join("../remote-exec-daemon-c89/build/posix/bin/remote-exec-daemon-c89");
    assert!(
        path.is_file(),
        "build the C89 POSIX daemon with `make -C crates/remote-exec-daemon-c89 posix`: {}",
        path.display()
    );
    path
}

struct DirectDeployment {
    tempdir: tempfile::TempDir,
    broker: BrokerProcess,
    daemon: tokio::process::Child,
}

impl DirectDeployment {
    async fn spawn() -> Self {
        let tempdir = tempfile::tempdir().expect("tempdir");
        let workdir = tempdir.path().display();
        let file_tools = support::shared::c89_file_tools::CONFIG;
        let reservation = tokio::net::TcpListener::bind("127.0.0.1:0")
            .await
            .expect("reserve daemon port");
        let port = reservation.local_addr().expect("reserved address").port();
        drop(reservation);

        let daemon_config = tempdir.path().join("daemon-c89.ini");
        std::fs::write(
            &daemon_config,
            format!(
                "target = {TARGET}\nconnection_mode = direct\nlisten_host = 127.0.0.1\nlisten_port = {port}\ndaemon_id = {DAEMON_ID}\nlog_level = info\nworkdir = {workdir}\n"
            ),
        )
        .expect("write daemon config");
        let mut command = tokio::process::Command::new(daemon_binary());
        command
            .arg(&daemon_config)
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .kill_on_drop(true);
        support::shared::apply_quiet_test_logging(&mut command);
        let daemon = command.spawn().expect("spawn C89 daemon");

        let broker_config = tempdir.path().join("broker.toml");
        let broker_state = tempdir.path().join("broker-state");
        std::fs::write(
            &broker_config,
            format!(
                "state_dir = \"{}\"\n\n[targets.\"{TARGET}\"]\nbase_url = \"http://127.0.0.1:{port}\"\nallow_insecure_http = true\nexpected_daemon_name = \"{TARGET}\"\n{file_tools}",
                broker_state.display()
            ),
        )
        .expect("write broker config");
        let broker = BrokerProcess::spawn(&broker_config, &tempdir.path().join("broker.log")).await;

        let deployment = Self {
            tempdir,
            broker,
            daemon,
        };
        deployment.wait_healthy().await;
        deployment
    }

    async fn wait_healthy(&self) {
        let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
        loop {
            let result = self
                .broker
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
                return;
            }
            assert!(
                tokio::time::Instant::now() < deadline,
                "C89 direct target did not become healthy:\n{}",
                self.broker.logs()
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
    }

    fn root(&self) -> &std::path::Path {
        self.tempdir.path()
    }

    async fn transfer(&self, arguments: Value) -> Value {
        let result = self
            .broker
            .call_tool("transfer_files", &arguments)
            .await
            .expect("transfer_files");
        if result.is_error {
            eprintln!("broker log:\n{}", self.broker.logs());
        }
        assert!(!result.is_error, "{}", result.text_output());
        result.structured_content
    }
}

impl Drop for DirectDeployment {
    fn drop(&mut self) {
        let _ = self.daemon.start_kill();
    }
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_direct_transfer_file_and_directory() {
    let deployment = DirectDeployment::spawn().await;
    let root = deployment.root();

    let source = root.join("direct-file-source.txt");
    let destination = root.join("direct-file-destination.txt");
    std::fs::write(&source, b"direct file payload").expect("write direct file source");
    let result = deployment
        .transfer(json!({
            "source": {"target": TARGET, "path": source.display().to_string()},
            "destination": {"target": TARGET, "path": destination.display().to_string()},
            "overwrite": "fail",
            "destination_mode": "exact",
            "create_parent": true
        }))
        .await;
    assert_eq!(
        std::fs::read_to_string(&destination).expect("read direct file destination"),
        "direct file payload"
    );
    assert_eq!(result["files_copied"], 1);
    assert_eq!(result["destination_state"], "created");

    let source_dir = root.join("direct-directory-source");
    let destination_dir = root.join("direct-directory-destination");
    std::fs::create_dir_all(source_dir.join("sub")).expect("create direct source dir");
    std::fs::write(source_dir.join("keep.txt"), b"direct keep").expect("write direct keep");
    std::fs::write(source_dir.join("skip.log"), b"direct skip").expect("write direct skip");
    std::fs::write(source_dir.join("sub/nested.txt"), b"direct nested")
        .expect("write direct nested");
    let result = deployment
        .transfer(json!({
            "source": {"target": TARGET, "path": source_dir.display().to_string()},
            "destination": {"target": TARGET, "path": destination_dir.display().to_string()},
            "exclude": ["*.log"],
            "overwrite": "merge",
            "destination_mode": "exact",
            "create_parent": true
        }))
        .await;
    assert_eq!(
        std::fs::read_to_string(destination_dir.join("keep.txt")).expect("read direct keep"),
        "direct keep"
    );
    assert_eq!(
        std::fs::read_to_string(destination_dir.join("sub/nested.txt"))
            .expect("read direct nested"),
        "direct nested"
    );
    assert!(!destination_dir.join("skip.log").exists());
    assert_eq!(result["files_copied"], 2);
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_direct_transfer_streams_large_file() {
    let deployment = DirectDeployment::spawn().await;
    let root = deployment.root();
    let source = root.join("direct-large-source.bin");
    let destination = root.join("direct-large-destination.bin");
    let payload: Vec<u8> = (0..8 * 1024 * 1024).map(|index| index as u8).collect();
    std::fs::write(&source, &payload).expect("write direct large source");
    let result = deployment
        .transfer(json!({
            "source": {"target": TARGET, "path": source.display().to_string()},
            "destination": {"target": TARGET, "path": destination.display().to_string()},
            "overwrite": "fail",
            "destination_mode": "exact",
            "create_parent": true
        }))
        .await;
    assert_eq!(
        std::fs::read(&destination).expect("read direct large destination"),
        payload
    );
    assert_eq!(result["bytes_copied"], payload.len() as u64);
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_direct_file_tools_workflow() {
    let deployment = DirectDeployment::spawn().await;
    support::shared::c89_file_tools::check_workflow(&deployment.broker, TARGET, deployment.root())
        .await;
}
