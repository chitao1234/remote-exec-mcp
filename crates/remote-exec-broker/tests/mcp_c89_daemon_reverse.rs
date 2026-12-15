#![cfg(unix)]

//! Reverse-mode integration checks for the C89 daemon.
//!
//! ```sh
//! make -C crates/remote-exec-daemon-c89 posix
//! cargo test -p remote-exec-broker --test mcp_c89_daemon_reverse -- --ignored
//! ```

#[path = "support/mod.rs"]
mod support;

use std::net::SocketAddr;
use std::path::PathBuf;
use std::process::Stdio;
use std::time::Duration;

use serde_json::{Value, json};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::watch;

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
        .join("../remote-exec-daemon-c89/build/posix/bin/remote-exec-daemon-c89");
    assert!(
        path.is_file(),
        "build the C89 POSIX daemon with `make -C crates/remote-exec-daemon-c89 posix`: {}",
        path.display()
    );
    path
}

struct PauseProxy {
    addr: SocketAddr,
    paused: watch::Sender<bool>,
    disconnect: watch::Sender<u64>,
    task: tokio::task::JoinHandle<()>,
}

impl PauseProxy {
    async fn spawn(target: SocketAddr) -> Self {
        let listener = TcpListener::bind("127.0.0.1:0")
            .await
            .expect("proxy listener");
        let addr = listener.local_addr().expect("proxy address");
        let (paused, _) = watch::channel(false);
        let (disconnect, _) = watch::channel(0u64);
        let paused_sender = paused.clone();
        let disconnect_sender = disconnect.clone();
        let task = tokio::spawn(async move {
            let mut disconnect_rx = disconnect_sender.subscribe();
            loop {
                let Ok((upstream, _)) = listener.accept().await else {
                    return;
                };
                let Ok(downstream) = TcpStream::connect(target).await else {
                    continue;
                };
                let (mut upstream_read, mut upstream_write) = upstream.into_split();
                let (mut downstream_read, mut downstream_write) = downstream.into_split();
                let mut paused_rx = paused_sender.subscribe();
                let started = *disconnect_rx.borrow_and_update();
                let upstream_copy = async {
                    let mut buffer = [0u8; 16384];
                    loop {
                        while *paused_rx.borrow() {
                            if paused_rx.changed().await.is_err() {
                                return;
                            }
                        }
                        tokio::select! {
                            changed = paused_rx.changed() => {
                                if changed.is_err() {
                                    return;
                                }
                            }
                            read = upstream_read.read(&mut buffer) => {
                                let Ok(read) = read else { return; };
                                if read == 0 {
                                    let _ = downstream_write.shutdown().await;
                                    return;
                                }
                                if downstream_write.write_all(&buffer[..read]).await.is_err() {
                                    return;
                                }
                            }
                        }
                    }
                };
                let downstream_copy = async {
                    let mut buffer = [0u8; 16384];
                    loop {
                        let read = match downstream_read.read(&mut buffer).await {
                            Ok(read) => read,
                            Err(_) => return,
                        };
                        if read == 0 {
                            let _ = upstream_write.shutdown().await;
                            return;
                        }
                        if upstream_write.write_all(&buffer[..read]).await.is_err() {
                            return;
                        }
                    }
                };
                tokio::select! {
                    _ = upstream_copy => {}
                    _ = downstream_copy => {}
                    _ = async {
                        while *disconnect_rx.borrow() == started {
                            if disconnect_rx.changed().await.is_err() {
                                return;
                            }
                        }
                    } => {}
                }
            }
        });
        Self {
            addr,
            paused,
            disconnect,
            task,
        }
    }

    fn pause(&self) {
        let _ = self.paused.send(true);
    }

    fn resume(&self) {
        let _ = self.paused.send(false);
    }

    fn disconnect(&self) {
        let next = *self.disconnect.borrow() + 1;
        let _ = self.disconnect.send(next);
    }
}

impl Drop for PauseProxy {
    fn drop(&mut self) {
        self.task.abort();
    }
}

struct Deployment {
    _tempdir: tempfile::TempDir,
    broker: BrokerProcess,
    daemon: tokio::process::Child,
    broker_target: String,
}

impl Deployment {
    async fn spawn() -> Self {
        Self::spawn_inner(false, TARGET, TARGET, TARGET).await.0
    }

    async fn spawn_with_proxy() -> (Self, PauseProxy) {
        let (deployment, proxy) = Self::spawn_inner(true, TARGET, TARGET, TARGET).await;
        (deployment, proxy.expect("proxy"))
    }

    async fn spawn_with_route() -> Self {
        Self::spawn_inner(
            false,
            "c89-public-route",
            "c89-advertised-name",
            "c89-public-route",
        )
        .await
        .0
    }

    async fn spawn_inner(
        use_proxy: bool,
        broker_target: &str,
        daemon_target: &str,
        route: &str,
    ) -> (Self, Option<PauseProxy>) {
        let tempdir = tempfile::tempdir().expect("tempdir");
        let workdir = tempdir.path().display();
        let file_tools = support::c89_file_tools::CONFIG;
        let broker_config = tempdir.path().join("broker.toml");
        let broker_state = tempdir.path().join("broker-state");
        std::fs::write(
            &broker_config,
            format!(
                "state_dir = \"{}\"\n\n[targets.\"{broker_target}\"]\nbase_url = \"reverse://\"\nexpected_daemon_name = \"{daemon_target}\"\n\n[reverse]\nlisten = \"127.0.0.1:0\"\ntransport = \"http\"\nallow_insecure_http = true\n{file_tools}",
                broker_state.display()
            ),
        )
        .expect("write broker config");

        let broker = BrokerProcess::spawn(&broker_config, &tempdir.path().join("broker.log")).await;
        let broker_reverse = broker.reverse_addr();
        let proxy = if use_proxy {
            Some(PauseProxy::spawn(broker_reverse).await)
        } else {
            None
        };
        let reverse_port = proxy
            .as_ref()
            .map(|proxy| proxy.addr.port())
            .unwrap_or_else(|| broker_reverse.port());

        let daemon_config = tempdir.path().join("daemon-c89.ini");
        std::fs::write(
            &daemon_config,
            format!(
                "target = {daemon_target}\nreverse_route = {route}\nconnection_mode = reverse\nreverse_broker_host = 127.0.0.1\nreverse_broker_port = {}\nreverse_transport = http\nreverse_allow_insecure_http = true\ndaemon_id = {DAEMON_ID}\nlog_level = info\nworkdir = {workdir}\n",
                reverse_port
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
        support::apply_quiet_test_logging(&mut command);
        let daemon = command.spawn().expect("spawn C89 daemon");

        let deployment = Self {
            _tempdir: tempdir,
            broker,
            daemon,
            broker_target: broker_target.to_owned(),
        };
        deployment.wait_healthy().await;
        (deployment, proxy)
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
                .any(|target| target["name"] == self.broker_target && target["healthy"] == true);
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

    async fn terminate_daemon(&mut self) {
        let pid = self.daemon.id().expect("daemon pid");
        let status = std::process::Command::new("kill")
            .arg("-TERM")
            .arg(pid.to_string())
            .status()
            .expect("send SIGTERM");
        assert!(status.success(), "kill -TERM failed");
        tokio::time::timeout(Duration::from_secs(5), self.daemon.wait())
            .await
            .expect("C89 daemon did not exit after SIGTERM")
            .expect("wait for C89 daemon");
    }

    async fn exec(&self, cmd: &str, yield_time_ms: u64) -> Value {
        let result = self
            .broker
            .call_tool(
                "exec_command",
                &json!({
                    "target": self.broker_target,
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
async fn c89_reverse_route_is_independent_of_the_advertised_target() {
    let deployment = Deployment::spawn_with_route().await;
    let result = deployment.exec("printf route-ok", 2_000).await;
    assert_eq!(result["status"], "exited", "{result}");
    assert_eq!(result["exit_code"], 0, "{result}");
    assert_eq!(result["output"], "route-ok", "{result}");
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_reverse_target_becomes_healthy() {
    let deployment = Deployment::spawn().await;
    let targets = deployment
        .broker
        .call_tool("list_targets", &json!({}))
        .await
        .unwrap();
    let target = targets.structured_content["targets"]
        .as_array()
        .unwrap()
        .iter()
        .find(|target| target["name"] == TARGET)
        .unwrap();
    assert_eq!(target["daemon_info"]["supports_transfer"], true);
}

#[cfg(target_os = "linux")]
fn daemon_cpu_ticks(pid: u32) -> u64 {
    let stat = std::fs::read_to_string(format!("/proc/{pid}/stat")).expect("read daemon stat");
    let fields: Vec<&str> = stat.split_whitespace().collect();
    fields[13].parse::<u64>().unwrap() + fields[14].parse::<u64>().unwrap()
}

#[cfg(target_os = "linux")]
#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_idle_loop_is_not_busy() {
    let deployment = Deployment::spawn().await;
    let pid = deployment.daemon.id().expect("daemon pid");
    let before = daemon_cpu_ticks(pid);
    tokio::time::sleep(Duration::from_secs(1)).await;
    let after = daemon_cpu_ticks(pid);
    assert!(
        after.saturating_sub(before) < 20,
        "idle daemon burned {} ticks in one second",
        after.saturating_sub(before)
    );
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
    assert!(
        large["original_token_count"]
            .as_u64()
            .is_some_and(|tokens| tokens >= 75_000),
        "{large}"
    );
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_transfer_aborts_on_transport_loss() {
    let (deployment, proxy) = Deployment::spawn_with_proxy().await;
    let root = deployment._tempdir.path();
    let source = root.join("transfer-loss-source.bin");
    let destination = root.join("transfer-loss-destination.bin");
    std::fs::write(&source, vec![0x5Au8; 32 * 1024 * 1024]).expect("write source");
    let input = json!({
        "source": {"target": TARGET, "path": source.display().to_string()},
        "destination": {"target": TARGET, "path": destination.display().to_string()},
        "overwrite": "merge",
        "destination_mode": "exact",
        "create_parent": true
    });
    let transfer = deployment.broker.call_tool("transfer_files", &input);
    tokio::pin!(transfer);
    tokio::select! {
        result = &mut transfer => {
            panic!("transfer completed before the transport was paused: {}", result.expect("transfer").text_output());
        }
        _ = tokio::time::sleep(Duration::from_millis(50)) => {}
    }
    proxy.pause();
    tokio::time::sleep(Duration::from_millis(100)).await;
    proxy.disconnect();
    proxy.resume();
    let result = tokio::time::timeout(Duration::from_secs(10), transfer)
        .await
        .expect("transfer did not finish after transport loss")
        .expect("transfer tool result");
    assert!(result.is_error, "{}", result.text_output());

    let recovered = deployment.exec("printf transfer-recovered", 2_000).await;
    assert_eq!(recovered["status"], "exited", "{recovered}");
    assert_eq!(recovered["output"], "transfer-recovered", "{recovered}");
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
async fn c89_exits_while_the_broker_is_not_reading() {
    let (mut deployment, proxy) = Deployment::spawn_with_proxy().await;
    let started = deployment.exec("yes a | head -c 67108864", 250).await;
    assert_eq!(started["status"], "running", "{started}");

    tokio::time::sleep(Duration::from_millis(500)).await;
    proxy.pause();
    tokio::time::sleep(Duration::from_millis(500)).await;

    // A blocking send would keep the daemon inside write(2) until the proxy
    // resumes; the non-blocking loop must still observe SIGTERM.
    deployment.terminate_daemon().await;
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_large_output_does_not_starve_another_session() {
    let deployment = Deployment::spawn().await;
    let big = deployment.exec("yes a | head -c 67108864", 250).await;
    assert_eq!(big["status"], "running", "{big}");

    let small = deployment.exec("printf 'small'", 2_000).await;
    assert_eq!(small["status"], "exited", "{small}");
    assert_eq!(small["output"], "small", "{small}");

    let session_id = big["session_id"]
        .as_str()
        .expect("big session id")
        .to_owned();
    let stopped = deployment
        .broker
        .call_tool(
            "write_stdin",
            &json!({"session_id": session_id, "chars": "^C", "yield_time_ms": 3_000}),
        )
        .await
        .expect("stop big session");
    assert!(!stopped.is_error, "{}", stopped.text_output());
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_shutdown_releases_a_running_session() {
    let mut deployment = Deployment::spawn().await;
    let pidfile = deployment._tempdir.path().join("shell.pid");
    let cmd = format!("echo $$ > {}; sleep 30", pidfile.display());
    let started = deployment.exec(&cmd, 250).await;
    assert_eq!(started["status"], "running", "{started}");

    let deadline = tokio::time::Instant::now() + Duration::from_secs(5);
    while !pidfile.is_file() {
        assert!(
            tokio::time::Instant::now() < deadline,
            "shell pid file was not created"
        );
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
    let shell_pid = std::fs::read_to_string(&pidfile)
        .expect("read shell pid")
        .trim()
        .to_owned();

    deployment.terminate_daemon().await;

    let deadline = tokio::time::Instant::now() + Duration::from_secs(5);
    loop {
        let alive = std::process::Command::new("kill")
            .arg("-0")
            .arg(&shell_pid)
            .stderr(Stdio::null())
            .status()
            .map(|status| status.success())
            .unwrap_or(false);
        if !alive {
            break;
        }
        assert!(
            tokio::time::Instant::now() < deadline,
            "shell {shell_pid} survived daemon shutdown"
        );
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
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
async fn c89_resumes_exec_after_transport_reconnect() {
    let (deployment, proxy) = Deployment::spawn_with_proxy().await;
    let started = deployment
        .exec("printf early; sleep 2; printf late", 250)
        .await;
    assert_eq!(started["status"], "running", "{started}");
    assert!(
        started["output"]
            .as_str()
            .unwrap_or_default()
            .contains("early"),
        "{started}"
    );
    let session_id = started["session_id"]
        .as_str()
        .expect("session id")
        .to_owned();

    proxy.disconnect();

    let deadline = tokio::time::Instant::now() + Duration::from_secs(15);
    loop {
        let polled = deployment
            .broker
            .call_tool(
                "write_stdin",
                &json!({"session_id": session_id, "yield_time_ms": 500}),
            )
            .await
            .expect("write_stdin poll after reconnect");
        if !polled.is_error {
            let result = polled.structured_content;
            if result["status"] == "exited" {
                // The broker consumed "early" before the disconnect; a resumed
                // stream must continue at that offset instead of replaying it.
                assert_eq!(result["output"], "late", "{result}");
                break;
            }
        }
        assert!(
            tokio::time::Instant::now() < deadline,
            "exec session did not resume after reconnect"
        );
        tokio::time::sleep(Duration::from_millis(50)).await;
    }
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_exec_rejects_non_pty_data_input() {
    let deployment = Deployment::spawn().await;
    let started = deployment.exec("sleep 30", 250).await;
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

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_reverse_apply_patch_workflow() {
    let deployment = Deployment::spawn().await;
    let path = deployment._tempdir.path().join("c89-patch.txt");
    let patch = format!(
        "*** Begin Patch\n*** Add File: {}\n+hello\n*** End Patch\n",
        path.display()
    );
    let added = deployment
        .broker
        .call_tool("apply_patch", &json!({"target": TARGET, "input": patch}))
        .await
        .expect("apply_patch add");
    assert!(!added.is_error, "{}", added.text_output());
    assert!(
        added.text_output().contains("A "),
        "{}",
        added.text_output()
    );
    assert_eq!(std::fs::read_to_string(&path).unwrap(), "hello\n");

    let patch = format!(
        "*** Begin Patch\n*** Update File: {}\n@@\n-hello\n+world\n*** End Patch\n",
        path.display()
    );
    let updated = deployment
        .broker
        .call_tool("apply_patch", &json!({"target": TARGET, "input": patch}))
        .await
        .expect("apply_patch update");
    assert!(!updated.is_error, "{}", updated.text_output());
    assert_eq!(std::fs::read_to_string(&path).unwrap(), "world\n");

    let patch = format!(
        "*** Begin Patch\n*** Delete File: {}\n*** End Patch\n",
        path.display()
    );
    let deleted = deployment
        .broker
        .call_tool("apply_patch", &json!({"target": TARGET, "input": patch}))
        .await
        .expect("apply_patch delete");
    assert!(!deleted.is_error, "{}", deleted.text_output());
    assert!(!path.exists());
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_reverse_file_tools_workflow() {
    let deployment = Deployment::spawn().await;
    support::c89_file_tools::check_workflow(&deployment.broker, TARGET, deployment._tempdir.path())
        .await;
}
