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
        .join("../remote-exec-daemon-c89/build/remote-exec-daemon-c89");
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
}

impl Deployment {
    async fn spawn() -> Self {
        Self::spawn_inner(false).await.0
    }

    async fn spawn_with_proxy() -> (Self, PauseProxy) {
        let (deployment, proxy) = Self::spawn_inner(true).await;
        (deployment, proxy.expect("proxy"))
    }

    async fn spawn_inner(use_proxy: bool) -> (Self, Option<PauseProxy>) {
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
                "target = {TARGET}\nconnection_mode = reverse\nreverse_broker_host = 127.0.0.1\nreverse_broker_port = {}\nreverse_transport = http\nreverse_allow_insecure_http = true\ndaemon_id = {DAEMON_ID}\nlog_level = info\n",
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
    assert!(large["total_bytes"].as_u64().unwrap() >= 300_000, "{large}");
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_transfer_roundtrip() {
    let deployment = Deployment::spawn().await;
    let source = deployment._tempdir.path().join("transfer-source.txt");
    let destination = deployment._tempdir.path().join("transfer-destination.txt");
    std::fs::write(&source, b"c89 transfer payload").expect("write transfer source");
    let result = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": source.display().to_string()},
                "destination": {"target": TARGET, "path": destination.display().to_string()},
                "overwrite": "fail",
                "destination_mode": "exact",
                "create_parent": true
            }),
        )
        .await
        .expect("transfer_files");
    if result.is_error {
        eprintln!("broker log:\n{}", deployment.broker.logs());
    }
    assert!(!result.is_error, "{}", result.text_output());
    assert_eq!(
        std::fs::read_to_string(&destination).expect("read transfer destination"),
        "c89 transfer payload"
    );
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_transfer_directory_and_exclude() {
    let deployment = Deployment::spawn().await;
    let root = deployment._tempdir.path();
    let source = root.join("transfer-source-dir");
    let destination = root.join("transfer-destination-dir");
    std::fs::create_dir_all(source.join("sub")).expect("create source dir");
    std::fs::write(source.join("keep.txt"), b"keep").expect("write keep");
    std::fs::write(source.join("skip.log"), b"skip").expect("write skip");
    std::fs::write(source.join("sub/keep.txt"), b"nested").expect("write nested");
    #[cfg(unix)]
    std::os::unix::fs::symlink("keep.txt", source.join("link.txt")).expect("create symlink");

    let result = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": source.display().to_string()},
                "destination": {"target": TARGET, "path": destination.display().to_string()},
                "exclude": ["*.log"],
                "overwrite": "merge",
                "destination_mode": "auto",
                "symlink_mode": "preserve",
                "create_parent": true
            }),
        )
        .await
        .expect("transfer_files");
    if result.is_error {
        eprintln!("broker log:\n{}", deployment.broker.logs());
    }
    assert!(!result.is_error, "{}", result.text_output());
    assert_eq!(
        std::fs::read_to_string(destination.join("keep.txt")).expect("read keep"),
        "keep"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("sub/keep.txt")).expect("read nested"),
        "nested"
    );
    assert!(!destination.join("skip.log").exists());
    #[cfg(unix)]
    assert_eq!(
        std::fs::read_link(destination.join("link.txt")).expect("read symlink"),
        std::path::PathBuf::from("keep.txt")
    );
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_transfer_overwrite_modes() {
    let deployment = Deployment::spawn().await;
    let root = deployment._tempdir.path();
    let source = root.join("overwrite-source.txt");
    let destination = root.join("overwrite-destination.txt");
    std::fs::write(&source, b"new").expect("write source");
    std::fs::write(&destination, b"old").expect("write destination");

    let failed = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": source.display().to_string()},
                "destination": {"target": TARGET, "path": destination.display().to_string()},
                "overwrite": "fail",
                "destination_mode": "exact",
                "create_parent": false
            }),
        )
        .await
        .expect("transfer_files fail");
    assert!(failed.is_error, "{}", failed.text_output());
    assert_eq!(
        failed.structured_content["error"]["code"],
        "transfer_destination_exists"
    );

    let merged = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": source.display().to_string()},
                "destination": {"target": TARGET, "path": destination.display().to_string()},
                "overwrite": "merge",
                "destination_mode": "exact",
                "create_parent": false
            }),
        )
        .await
        .expect("transfer_files merge");
    assert!(!merged.is_error, "{}", merged.text_output());
    assert_eq!(std::fs::read(&destination).expect("read merged"), b"new");

    let source_dir = root.join("replace-source-dir");
    let destination_dir = root.join("replace-destination-dir");
    std::fs::create_dir_all(&source_dir).expect("create replace source");
    std::fs::write(source_dir.join("kept.txt"), b"kept").expect("write replace source");
    std::fs::create_dir_all(&destination_dir).expect("create replace destination");
    std::fs::write(destination_dir.join("stale.txt"), b"stale").expect("write stale");
    let replaced = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": source_dir.display().to_string()},
                "destination": {"target": TARGET, "path": destination_dir.display().to_string()},
                "overwrite": "replace",
                "destination_mode": "exact",
                "create_parent": false
            }),
        )
        .await
        .expect("transfer_files replace");
    assert!(!replaced.is_error, "{}", replaced.text_output());
    assert!(destination_dir.join("kept.txt").exists());
    assert!(!destination_dir.join("stale.txt").exists());
    assert_eq!(
        replaced.structured_content["destination_state"],
        "replaced",
        "{}",
        replaced.text_output()
    );
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_transfer_rejects_relative_paths() {
    let deployment = Deployment::spawn().await;
    let destination = deployment._tempdir.path().join("relative-destination.txt");

    let result = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": "relative-source.txt"},
                "destination": {"target": TARGET, "path": destination.display().to_string()},
                "overwrite": "merge",
                "destination_mode": "exact",
                "create_parent": true
            }),
        )
        .await
        .expect("transfer_files relative");
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(
        result.structured_content["error"]["code"],
        "transfer_path_not_absolute",
        "{}",
        result.text_output()
    );

    let source = deployment._tempdir.path().join("relative-source.txt");
    std::fs::write(&source, b"x").expect("write source");
    let result = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": source.display().to_string()},
                "destination": {"target": TARGET, "path": "relative-destination.txt"},
                "overwrite": "merge",
                "destination_mode": "exact",
                "create_parent": true
            }),
        )
        .await
        .expect("transfer_files relative destination");
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(
        result.structured_content["error"]["code"],
        "transfer_path_not_absolute",
        "{}",
        result.text_output()
    );
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_transfer_skips_special_files() {
    let deployment = Deployment::spawn().await;
    let root = deployment._tempdir.path();
    let fifo = root.join("transfer-source.fifo");
    let status = std::process::Command::new("mkfifo")
        .arg(&fifo)
        .status()
        .expect("run mkfifo");
    assert!(status.success(), "mkfifo failed");

    let fifo_destination = root.join("transfer-fifo-destination");
    let fifo_result = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": fifo.display().to_string()},
                "destination": {"target": TARGET, "path": fifo_destination.display().to_string()},
                "overwrite": "merge",
                "destination_mode": "exact",
                "create_parent": true
            }),
        )
        .await
        .expect("transfer_files fifo root");
    assert!(fifo_result.is_error, "{}", fifo_result.text_output());
    assert_eq!(
        fifo_result.structured_content["error"]["code"],
        "transfer_source_unsupported",
        "{}",
        fifo_result.text_output()
    );

    let source_dir = root.join("transfer-special-source");
    let destination_dir = root.join("transfer-special-destination");
    std::fs::create_dir_all(&source_dir).expect("create special source");
    std::fs::write(source_dir.join("regular.txt"), b"regular").expect("write regular");
    let status = std::process::Command::new("mkfifo")
        .arg(source_dir.join("skip.fifo"))
        .status()
        .expect("run mkfifo in directory");
    assert!(status.success(), "mkfifo in directory failed");
    let directory_result = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": source_dir.display().to_string()},
                "destination": {"target": TARGET, "path": destination_dir.display().to_string()},
                "overwrite": "merge",
                "destination_mode": "exact",
                "create_parent": true
            }),
        )
        .await
        .expect("transfer_files special directory");
    assert!(
        !directory_result.is_error,
        "{}",
        directory_result.text_output()
    );
    assert!(destination_dir.join("regular.txt").exists());
    assert!(!destination_dir.join("skip.fifo").exists());
    assert!(
        directory_result.structured_content["warnings"]
            .as_array()
            .is_some_and(|warnings| warnings
                .iter()
                .any(|warning| { warning["code"] == "transfer_skipped_unsupported_entry" })),
        "{}",
        directory_result.text_output()
    );
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_transfer_multi_root_and_parents() {
    let deployment = Deployment::spawn().await;
    let root = deployment._tempdir.path();
    let source_a = root.join("multi-a.txt");
    let source_b = root.join("multi-b.txt");
    let destination = root.join("multi-destination");
    let missing_parent_destination = root.join("missing-parent/child/file.txt");
    std::fs::write(&source_a, b"a").expect("write a");
    std::fs::write(&source_b, b"b").expect("write b");
    std::fs::create_dir_all(&destination).expect("create destination");

    let missing_parent = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": source_a.display().to_string()},
                "destination": {"target": TARGET, "path": missing_parent_destination.display().to_string()},
                "overwrite": "merge",
                "destination_mode": "exact",
                "create_parent": false
            }),
        )
        .await
        .expect("transfer_files missing parent");
    assert!(missing_parent.is_error, "{}", missing_parent.text_output());
    assert_eq!(
        missing_parent.structured_content["error"]["code"],
        "transfer_parent_missing",
        "{}",
        missing_parent.text_output()
    );

    let created_parent_destination = root.join("created-parent/child/file.txt");
    let created_parent = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": TARGET, "path": source_a.display().to_string()},
                "destination": {"target": TARGET, "path": created_parent_destination.display().to_string()},
                "overwrite": "merge",
                "destination_mode": "exact",
                "create_parent": true
            }),
        )
        .await
        .expect("transfer_files create parent");
    assert!(!created_parent.is_error, "{}", created_parent.text_output());
    assert_eq!(
        std::fs::read_to_string(&created_parent_destination).expect("read created parent file"),
        "a"
    );

    let multi = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "sources": [
                    {"target": TARGET, "path": source_a.display().to_string()},
                    {"target": TARGET, "path": source_b.display().to_string()}
                ],
                "destination": {"target": TARGET, "path": destination.display().to_string()},
                "overwrite": "merge",
                "destination_mode": "into_directory",
                "create_parent": true
            }),
        )
        .await
        .expect("transfer_files multi");
    assert!(!multi.is_error, "{}", multi.text_output());
    assert_eq!(
        std::fs::read_to_string(destination.join("multi-a.txt")).expect("read a"),
        "a"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("multi-b.txt")).expect("read b"),
        "b"
    );
    assert_eq!(multi.structured_content["source_type"], "multiple");
    assert_eq!(multi.structured_content["files_copied"].as_u64(), Some(2));
    assert_eq!(
        multi.structured_content["committed_paths"]
            .as_array()
            .map(Vec::len),
        Some(2)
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
