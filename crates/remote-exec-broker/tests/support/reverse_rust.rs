//! Real Rust reverse endpoints. Broker listeners bind once on port zero; tests
//! keep any delayed/proxied listener owned until its relay is enabled.

use std::net::SocketAddr;
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::time::Duration;

use remote_exec_test_support::certs::TestCerts;
use rmcp::{RoleClient, ServiceExt, model::CallToolRequestParams, service::RunningService};
use tokio_util::sync::CancellationToken;

use crate::support::blocking_child_process::BlockingChildProcess;
use crate::support::fixture::{DummyClientHandler, ToolResult, mcp_tool_name};
use crate::support::test_helpers::{DEFAULT_TEST_TARGET, toml_string};

pub const BROKER_ID: &str = "00000000-0000-4000-8000-0000000000a1";
pub const DAEMON_ID: &str = "00000000-0000-4000-8000-0000000000b2";
const READY_TIMEOUT: Duration = Duration::from_secs(15);

pub struct RustReverseBroker {
    pub addr: SocketAddr,
    client: RunningService<RoleClient, DummyClientHandler>,
    log_path: PathBuf,
}

impl RustReverseBroker {
    pub async fn spawn(
        root: &Path,
        broker_id: &str,
        expected_daemon_id: Option<&str>,
        tls: Option<&TestCerts>,
    ) -> Self {
        std::fs::create_dir_all(root).unwrap();
        let config_path = root.join("broker.toml");
        let identity = expected_daemon_id
            .map(|id| format!("expected_daemon_id = {}\n", toml_string(id)))
            .unwrap_or_default();
        let transport = match tls {
            Some(certs) => format!(
                "transport = \"tls\"\n[reverse.tls]\ncert_pem = {}\nkey_pem = {}\nca_pem = {}\n",
                toml_string(&certs.client_cert.display().to_string()),
                toml_string(&certs.client_key.display().to_string()),
                toml_string(&certs.ca_cert.display().to_string()),
            ),
            None => "transport = \"http\"\nallow_insecure_http = true\n".into(),
        };
        std::fs::write(
            &config_path,
            format!(
                "broker_id = {}\nstate_dir = {}\n[exec_output]\ndir = {}\n[targets.{DEFAULT_TEST_TARGET}]\nbase_url = \"reverse://\"\n{identity}[reverse]\nlisten = \"127.0.0.1:0\"\n{transport}",
                toml_string(broker_id),
                toml_string(&root.join("state").display().to_string()),
                toml_string(&root.join("transcripts").display().to_string()),
            ),
        )
        .unwrap();
        let log_path = root.join("broker.log");
        let mut command = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec-broker"));
        command
            .arg(config_path)
            .env("REMOTE_EXEC_LOG", "warn,remote_exec_broker=info")
            .stderr(Stdio::from(std::fs::File::create(&log_path).unwrap()));
        let transport = BlockingChildProcess::spawn(command).unwrap();
        let client = tokio::time::timeout(READY_TIMEOUT, DummyClientHandler.serve(transport))
            .await
            .expect("reverse broker MCP initialization timed out")
            .unwrap();
        // MCP initialize completes after build_state has bound the reverse
        // listener and written this startup record. No preallocated port or
        // race between releasing a socket and the broker binding it is needed.
        let logs = std::fs::read_to_string(&log_path).unwrap();
        let addr = logs
            .lines()
            .filter(|line| line.contains("broker reverse listener bound"))
            .find_map(|line| {
                let start = line.find("listen=")? + "listen=".len();
                line[start..]
                    .split_whitespace()
                    .next()?
                    .trim_matches('"')
                    .parse()
                    .ok()
            })
            .unwrap_or_else(|| panic!("reverse broker did not report its bound address:\n{logs}"));
        Self {
            addr,
            client,
            log_path,
        }
    }

    pub async fn call_tool(&self, name: &str, arguments: serde_json::Value) -> ToolResult {
        let result = self
            .client
            .call_tool(
                CallToolRequestParams::new(mcp_tool_name(name))
                    .with_arguments(arguments.as_object().unwrap().clone()),
            )
            .await
            .unwrap();
        ToolResult::from_call_tool_result(result)
    }

    pub async fn target_healthy(&self) -> bool {
        let result = self.call_tool("list_targets", serde_json::json!({})).await;
        assert!(!result.is_error, "{}", result.text_output);
        result.structured_content["targets"]
            .as_array()
            .unwrap()
            .iter()
            .any(|target| target["name"] == DEFAULT_TEST_TARGET && target["healthy"] == true)
    }

    pub async fn assert_exec(&self, marker: &str) {
        let mut last_error = String::new();
        let result = tokio::time::timeout(READY_TIMEOUT, async {
            loop {
                let result = self
                    .call_tool(
                        "exec_command",
                        serde_json::json!({
                            "target": DEFAULT_TEST_TARGET,
                            "cmd": format!("echo {marker}"),
                            "tty": false,
                            "login": false,
                            "yield_time_ms": 5000,
                        }),
                    )
                    .await;
                if !result.is_error {
                    return result;
                }
                last_error = result.text_output;
                tokio::time::sleep(Duration::from_millis(25)).await;
            }
        })
        .await
        .unwrap_or_else(|_| {
            panic!(
                "reverse daemon did not execute {marker}: {last_error}\n{}",
                std::fs::read_to_string(&self.log_path).unwrap()
            )
        });
        assert_eq!(
            result.structured_content["exit_code"], 0,
            "{}",
            result.text_output
        );
        assert!(
            result.structured_content["session_id"].is_null(),
            "{}",
            result.text_output
        );
        assert!(
            result.text_output.contains(marker),
            "{}",
            result.text_output
        );
    }

    pub async fn shutdown(&mut self) {
        tokio::time::timeout(READY_TIMEOUT, self.client.close())
            .await
            .expect("reverse broker did not shut down")
            .unwrap();
    }
}

pub struct RustReverseDaemon {
    stop: CancellationToken,
    task: Option<tokio::task::JoinHandle<anyhow::Result<()>>>,
}

impl RustReverseDaemon {
    pub fn spawn(
        root: &Path,
        address: SocketAddr,
        alternatives: &[SocketAddr],
        expected_broker_id: Option<&str>,
        tls: Option<&TestCerts>,
        registration_timeout_ms: u64,
    ) -> Self {
        std::fs::create_dir_all(root).unwrap();
        let identity = expected_broker_id
            .map(|id| format!("expected_broker_id = {}\n", toml_string(id)))
            .unwrap_or_default();
        let transport = match tls {
            Some(certs) => format!(
                "transport = \"tls\"\n[reverse.tls]\ncert_pem = {}\nkey_pem = {}\nca_pem = {}\nserver_name = \"localhost\"\n",
                toml_string(&certs.daemon_cert.display().to_string()),
                toml_string(&certs.daemon_key.display().to_string()),
                toml_string(&certs.ca_cert.display().to_string()),
            ),
            None => "transport = \"http\"\nallow_insecure_http = true\n".into(),
        };
        let alternatives = toml::Value::Array(
            alternatives
                .iter()
                .map(|address| toml::Value::String(address.to_string()))
                .collect(),
        );
        let config: remote_exec_daemon::config::DaemonConfig = toml::from_str(&format!(
            "target = \"{DEFAULT_TEST_TARGET}\"\ndaemon_id = \"{DAEMON_ID}\"\nstate_dir = {}\ndefault_workdir = {}\npty = \"none\"\nconnection_mode = \"reverse\"\n{identity}[exec_replay]\ndir = {}\n[exec_output]\ndir = {}\n[reverse]\nbroker_addr = \"{address}\"\nalternative_addresses = {alternatives}\nconnect_timeout_ms = 1000\nregistration_timeout_ms = {registration_timeout_ms}\nreconnect_min_ms = 50\nreconnect_max_ms = 100\n{transport}",
            toml_string(&root.join("state").display().to_string()),
            toml_string(&root.display().to_string()),
            toml_string(&root.join("replay").display().to_string()),
            toml_string(&root.join("transcripts").display().to_string()),
        ))
        .unwrap();
        assert_eq!(config.expected_broker_id.as_deref(), expected_broker_id);
        let stop = CancellationToken::new();
        let shutdown = stop.clone();
        let task = tokio::spawn(remote_exec_daemon::run_until(
            config.into_validated().unwrap(),
            async move { shutdown.cancelled().await },
        ));
        Self {
            stop,
            task: Some(task),
        }
    }

    pub async fn shutdown(&mut self) {
        self.stop.cancel();
        if let Some(task) = self.task.take() {
            tokio::time::timeout(READY_TIMEOUT, task)
                .await
                .expect("reverse daemon did not shut down")
                .unwrap()
                .unwrap();
        }
    }
}

impl Drop for RustReverseDaemon {
    fn drop(&mut self) {
        self.stop.cancel();
    }
}
