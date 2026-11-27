#![cfg(unix)]

//! Reverse-mode integration checks for the C89 daemon.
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

use serde_json::{Value, json};

use support::broker_process::BrokerProcess;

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

struct Deployment {
    _tempdir: tempfile::TempDir,
    broker: BrokerProcess,
    daemon: tokio::process::Child,
}

impl Deployment {
    async fn spawn() -> Self {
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

        let broker = BrokerProcess::spawn(&broker_config, &tempdir.path().join("broker.log")).await;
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
        let daemon = command.spawn().expect("spawn C89 daemon");

        let deployment = Self {
            _tempdir: tempdir,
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
                "C89 reverse target did not become healthy:\n{}",
                self.broker.logs()
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
    }

    async fn exec(&self, cmd: &str, yield_time_ms: u64) -> Value {
        let result = self
            .broker
            .call_tool(
                "exec_command",
                &json!({
                    "target": TARGET,
                    "cmd": cmd,
                    "shell": "/bin/sh",
                    "login": false,
                    "tty": false,
                    "yield_time_ms": yield_time_ms
                }),
            )
            .await
            .expect("exec_command");
        assert!(!result.is_error, "{}", result.text_output());
        result.structured_content
    }
}

impl Drop for Deployment {
    fn drop(&mut self) {
        let _ = self.daemon.start_kill();
    }
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_reverse_target_becomes_healthy() {
    let deployment = Deployment::spawn().await;
    drop(deployment);
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_exec_runs_command_and_reports_output() {
    let deployment = Deployment::spawn().await;
    let result = deployment.exec("printf 'exec-ok'", 2_000).await;
    assert_eq!(result["status"], "exited", "{result}");
    assert_eq!(result["exit_code"], 0, "{result}");
    assert_eq!(result["output"], "exec-ok", "{result}");
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_exec_reports_nonzero_exit_and_large_output() {
    let deployment = Deployment::spawn().await;
    let exit = deployment.exec("exit 7", 2_000).await;
    assert_eq!(exit["status"], "exited", "{exit}");
    assert_eq!(exit["exit_code"], 7, "{exit}");

    let large = deployment
        .exec("head -c 300000 /dev/zero | tr '\\0' 'a'", 10_000)
        .await;
    assert_eq!(large["status"], "exited", "{large}");
    assert_eq!(large["exit_code"], 0, "{large}");
    assert!(large["total_bytes"].as_u64().unwrap() >= 300_000, "{large}");
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_exec_reports_spawn_failures() {
    let deployment = Deployment::spawn().await;
    let missing_shell = deployment
        .broker
        .call_tool(
            "exec_command",
            &json!({
                "target": TARGET,
                "cmd": "true",
                "shell": "/nonexistent/c89-shell",
                "login": false,
                "tty": false,
                "yield_time_ms": 1_000
            }),
        )
        .await
        .expect("exec_command");
    assert!(missing_shell.is_error, "{}", missing_shell.text_output());
    assert_eq!(
        missing_shell.structured_content["error"]["code"],
        "bad_request",
        "{}",
        missing_shell.text_output()
    );

    let missing_workdir = deployment
        .broker
        .call_tool(
            "exec_command",
            &json!({
                "target": TARGET,
                "cmd": "true",
                "shell": "/bin/sh",
                "login": false,
                "tty": false,
                "workdir": "/nonexistent/c89-workdir",
                "yield_time_ms": 1_000
            }),
        )
        .await
        .expect("exec_command");
    assert!(
        missing_workdir.is_error,
        "{}",
        missing_workdir.text_output()
    );
    assert_eq!(
        missing_workdir.structured_content["error"]["code"],
        "bad_request",
        "{}",
        missing_workdir.text_output()
    );
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_exec_interrupts_a_non_pty_session() {
    let deployment = Deployment::spawn().await;
    let started = deployment
        .exec(
            "trap 'printf interrupted; exit 7' INT; printf ready; while :; do sleep 1; done",
            250,
        )
        .await;
    assert_eq!(started["status"], "running", "{started}");
    let session_id = started["session_id"]
        .as_str()
        .expect("session id")
        .to_owned();

    let polled = deployment
        .broker
        .call_tool(
            "write_stdin",
            &json!({"session_id": session_id, "yield_time_ms": 100}),
        )
        .await
        .expect("write_stdin poll");
    assert!(!polled.is_error, "{}", polled.text_output());
    assert_eq!(polled.structured_content["status"], "running");

    let result = deployment
        .broker
        .call_tool(
            "write_stdin",
            &json!({"session_id": session_id, "chars": "^C", "yield_time_ms": 3_000}),
        )
        .await
        .expect("write_stdin interrupt");
    assert!(!result.is_error, "{}", result.text_output());
    let result = result.structured_content;
    assert_eq!(result["status"], "exited", "{result}");
    assert_eq!(result["exit_code"], 7, "{result}");
    assert!(
        result["output"]
            .as_str()
            .unwrap_or_default()
            .contains("interrupted"),
        "{result}"
    );
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_exec_rejects_non_pty_data_input() {
    let deployment = Deployment::spawn().await;
    let started = deployment.exec("read line; printf done", 250).await;
    assert_eq!(started["status"], "running", "{started}");
    let session_id = started["session_id"]
        .as_str()
        .expect("session id")
        .to_owned();

    let result = deployment
        .broker
        .call_tool(
            "write_stdin",
            &json!({"session_id": session_id, "chars": "ping\n", "yield_time_ms": 1_000}),
        )
        .await
        .expect("write_stdin data");
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(
        result.structured_content["error"]["code"],
        "invalid_non_pty_input",
        "{}",
        result.text_output()
    );
}
