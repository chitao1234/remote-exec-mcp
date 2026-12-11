#![cfg(target_os = "linux")]

mod support;

#[path = "support/cpp_memory_profile.rs"]
mod cpp;

use std::io::Write;
use std::net::{SocketAddr, TcpListener};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::Duration;

use remote_exec_mux::BoxedIoStream;
use remote_exec_proto::generated::messages::message;
use remote_exec_proto::rpc::ExecStartRequest;
use remote_exec_proto::wire_contract::{ExecOpen, ExecReleaseMode};

const PROFILE_BROKER_ID: &str = "00000000-0000-4000-8000-0000000000b1";

fn profile_setting(name: &str, default: usize) -> usize {
    std::env::var(name)
        .ok()
        .map(|value| value.parse().expect("valid memory-profile setting"))
        .unwrap_or(default)
}

fn free_local_address() -> SocketAddr {
    TcpListener::bind("127.0.0.1:0")
        .unwrap()
        .local_addr()
        .unwrap()
}

fn write_daemon_config(tempdir: &Path, listen: SocketAddr, max_sessions: usize) -> PathBuf {
    let workdir = tempdir.join("workdir");
    std::fs::create_dir_all(&workdir).unwrap();
    let config_path = tempdir.join("daemon.toml");
    let config = format!(
        r#"target = "memory-profile"
daemon_id = "00000000-0000-4000-8000-0000000000b2"
listen = {}
default_workdir = {}
state_dir = {}
transport = "http"
pty = "none"
max_open_sessions = {max_sessions}
exec_replay = {{ dir = {} }}
exec_output = {{ dir = {} }}
"#,
        support::test_helpers::toml_string(&listen.to_string()),
        support::test_helpers::toml_string(&workdir.display().to_string()),
        support::test_helpers::toml_string(&tempdir.join("state").display().to_string()),
        support::test_helpers::toml_string(&tempdir.join("replay").display().to_string()),
        support::test_helpers::toml_string(&tempdir.join("transcripts").display().to_string()),
    );
    let mut file = std::fs::File::create(&config_path).unwrap();
    file.write_all(config.as_bytes()).unwrap();
    config_path
}

struct ProfiledDaemon {
    launcher: tokio::process::Child,
    daemon_pid: Option<u32>,
}

impl ProfiledDaemon {
    fn new(profile_dir: &Path, config_path: &Path, profile_mode: &str) -> Self {
        let profile_path = profile_dir.join(format!("daemon-{profile_mode}.heaptrack"));
        let log_path = profile_dir.join("daemon.log");
        let log = std::fs::File::create(log_path).unwrap();
        let mut command = tokio::process::Command::new("heaptrack");
        command
            .arg("-o")
            .arg(profile_path)
            .arg(env!("CARGO_BIN_EXE_remote-exec-daemon"))
            .arg(config_path)
            .stdout(Stdio::from(log.try_clone().unwrap()))
            .stderr(Stdio::from(log))
            .kill_on_drop(true);
        Self {
            launcher: command.spawn().expect("start heaptrack daemon"),
            daemon_pid: None,
        }
    }

    fn refresh_daemon_pid(&mut self) -> Option<u32> {
        let launcher_pid = self.launcher.id()?;
        self.daemon_pid = child_processes(launcher_pid)
            .into_iter()
            .find(|pid| process_command_line(*pid).contains("remote-exec-daemon"));
        self.daemon_pid
    }

    async fn shutdown(mut self) {
        let daemon_pid = self
            .daemon_pid
            .or_else(|| self.refresh_daemon_pid())
            .expect("find profiled daemon process");
        signal_process(daemon_pid).expect("send SIGTERM to profiled daemon");
        let status = tokio::time::timeout(Duration::from_secs(30), self.launcher.wait())
            .await
            .expect("heaptrack did not finish after daemon shutdown")
            .expect("wait for heaptrack daemon");
        assert!(status.success(), "heaptrack exited with {status}");
        self.daemon_pid = None;
    }
}

impl Drop for ProfiledDaemon {
    fn drop(&mut self) {
        if let Some(pid) = self.daemon_pid.or_else(|| self.refresh_daemon_pid()) {
            let _ = signal_process(pid);
        }
        let _ = self.launcher.start_kill();
    }
}

fn child_processes(pid: u32) -> Vec<u32> {
    let path = format!("/proc/{pid}/task/{pid}/children");
    std::fs::read_to_string(path)
        .unwrap_or_default()
        .split_whitespace()
        .filter_map(|child| child.parse().ok())
        .collect()
}

fn process_command_line(pid: u32) -> String {
    std::fs::read(format!("/proc/{pid}/cmdline"))
        .map(|bytes| String::from_utf8_lossy(&bytes).replace('\0', " "))
        .unwrap_or_default()
}

fn signal_process(pid: u32) -> std::io::Result<()> {
    let pid_text = pid.to_string();
    let status = Command::new("kill").args(["-TERM", &pid_text]).status()?;
    if status.success() {
        Ok(())
    } else {
        Err(std::io::Error::other(format!("kill returned {status}")))
    }
}

async fn wait_for_daemon(addr: SocketAddr, daemon: &mut ProfiledDaemon) {
    let deadline = tokio::time::Instant::now() + Duration::from_secs(30);
    loop {
        if daemon.launcher.try_wait().unwrap().is_some() {
            panic!("profiled daemon exited during startup");
        }
        daemon.refresh_daemon_pid();
        let ready = tokio::time::timeout(Duration::from_secs(1), async {
            let Ok(stream) = tokio::net::TcpStream::connect(addr).await else {
                return false;
            };
            let Ok(_mux) = support::mux_client::try_candidate_io(
                Box::new(stream) as Box<dyn BoxedIoStream>,
                PROFILE_BROKER_ID,
            )
            .await
            else {
                return false;
            };
            true
        })
        .await;
        if matches!(ready, Ok(true)) {
            return;
        }
        assert!(
            tokio::time::Instant::now() < deadline,
            "profiled daemon did not start"
        );
        tokio::time::sleep(Duration::from_millis(25)).await;
    }
}

async fn start_profile_command(
    mux: &support::mux_client::TestMux,
    output_bytes: usize,
    start_marker: &Path,
) -> (remote_exec_mux::MuxStream, String) {
    let chunk_size = 16 * 1024;
    let full_chunks = output_bytes / chunk_size;
    let remainder = output_bytes % chunk_size;
    let inter_chunk_delay = if std::env::var_os("REMOTE_EXEC_MEMORY_PROFILE_BURST").is_some() {
        ""
    } else {
        "system(\"sleep 0.01\");"
    };
    let command = format!(
        "while [ ! -e '{}' ]; do sleep 0.01; done; env -u LD_PRELOAD awk -v chunk_size={chunk_size} -v full_chunks={full_chunks} -v remainder={remainder} 'BEGIN {{ chunk = sprintf(\"%\" chunk_size \"s\", \"x\"); for (i = 0; i < full_chunks; i++) {{ printf \"%s\", chunk; fflush(); {inter_chunk_delay} }} if (remainder > 0) printf \"%s\", substr(chunk, 1, remainder) }}'",
        start_marker.display(),
    );
    let mut stream = mux
        .write_request::<message::ExecOpen>(&ExecOpen::Start(ExecStartRequest {
            cmd: command,
            workdir: None,
            shell: None,
            tty: false,
            login: Some(false),
        }))
        .await;
    let response = support::rpc_codec::read_reply::<message::ExecOpened>(&mut stream)
        .await
        .unwrap();
    support::exec::accept_start(&mut stream).await;

    (stream, response.daemon_session_id)
}

async fn collect_profile_command(
    mux: &support::mux_client::TestMux,
    mut stream: remote_exec_mux::MuxStream,
    daemon_session_id: String,
    output_bytes: usize,
) -> usize {
    let (output, exit) = tokio::time::timeout(
        Duration::from_secs(60),
        support::exec::collect_to_exit(&mut stream),
    )
    .await
    .expect("profile command output timed out");
    assert_eq!(output.len(), output_bytes);
    support::exec::release(
        mux,
        &daemon_session_id,
        ExecReleaseMode::Committed(exit.final_offset),
    )
    .await;
    output.len()
}

#[tokio::test]
#[ignore = "run through scripts/profile_rust_memory.py"]
async fn daemon_profile_load() {
    let profile_dir = std::env::var_os("REMOTE_EXEC_MEMORY_PROFILE_DIR")
        .map(PathBuf::from)
        .expect("profile runner sets REMOTE_EXEC_MEMORY_PROFILE_DIR");
    let commands = profile_setting("REMOTE_EXEC_MEMORY_PROFILE_COMMANDS", 24);
    let output_bytes = profile_setting("REMOTE_EXEC_MEMORY_PROFILE_OUTPUT_BYTES", 1024 * 1024);
    assert!(commands > 0);
    assert!(output_bytes > 0);

    let tempdir = tempfile::tempdir().unwrap();
    let listen = free_local_address();
    let config_path = write_daemon_config(tempdir.path(), listen, commands.max(64));
    let profile_mode =
        std::env::var("REMOTE_EXEC_MEMORY_PROFILE_MODE").unwrap_or_else(|_| "load".to_string());
    let mut daemon = ProfiledDaemon::new(&profile_dir, &config_path, &profile_mode);
    wait_for_daemon(listen, &mut daemon).await;

    if profile_mode == "idle" {
        tokio::time::sleep(Duration::from_secs(1)).await;
        daemon.shutdown().await;
        return;
    }

    let mux = support::mux_client::connect(listen, PROFILE_BROKER_ID).await;
    let start_marker = tempdir.path().join("start-profile-commands");

    let starts = (0..commands).map(|_| start_profile_command(&mux, output_bytes, &start_marker));
    let started = futures_util::future::join_all(starts).await;
    // Keep every process alive before releasing the same output burst window.
    std::fs::write(start_marker, b"start").unwrap();
    let workload = started.into_iter().map(|(stream, daemon_session_id)| {
        collect_profile_command(&mux, stream, daemon_session_id, output_bytes)
    });
    let completed = futures_util::future::join_all(workload).await;
    assert_eq!(completed.len(), commands);
    assert!(completed.into_iter().all(|bytes| bytes == output_bytes));

    daemon.shutdown().await;
}
