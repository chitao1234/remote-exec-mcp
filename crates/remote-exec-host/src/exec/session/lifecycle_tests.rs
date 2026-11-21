//! Independent native processes exercise exit, inherited output and stop policy.
use std::io::Write;
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

use super::{SessionExit, SpawnCommand};
use crate::config::ProcessEnvironment;

const FIXTURE: &str = "exec::session::lifecycle_tests::native_fixture";
const ROLE: &str = "REMOTE_EXEC_LIFECYCLE_FIXTURE";

#[tokio::test]
async fn repeated_spawn_failures_leave_no_replay_files() {
    fn count_files(path: &std::path::Path) -> usize {
        std::fs::read_dir(path)
            .unwrap()
            .map(|item| {
                let item = item.unwrap();
                if item.file_type().unwrap().is_dir() {
                    count_files(&item.path())
                } else {
                    1
                }
            })
            .sum()
    }
    let root = tempfile::tempdir().unwrap();
    let replay = crate::exec::replay_root::ReplayRoot::new(
        crate::config::ExecReplayConfig {
            dir: root.path().to_path_buf(),
            ..Default::default()
        },
        "failed-spawns".into(),
    );
    let command = SpawnCommand::from_argv(&[root
        .path()
        .join("missing-executable")
        .to_string_lossy()
        .into_owned()])
    .unwrap();
    for tty in [false, true] {
        if tty && !super::supports_pty() {
            continue;
        }
        for _ in 0..4 {
            assert!(
                super::spawn::spawn_with_windows_pty_backend_override(
                    &command,
                    root.path(),
                    tty,
                    None,
                    &ProcessEnvironment::capture_current(),
                    &replay,
                )
                .is_err()
            );
            assert_eq!(count_files(root.path()), 0);
        }
    }
}

#[tokio::test]
async fn dropping_an_unstored_source_removes_replay_while_a_snapshot_is_retained() {
    let session = fixture_session("root-running", false, None).await;
    let output = session.output_handle();
    let path = output.replay_path().unwrap().to_path_buf();
    assert!(path.exists());
    drop(session);
    tokio::time::timeout(Duration::from_secs(5), async {
        while path.exists() {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    })
    .await
    .expect("unstored source must retire its replay independently of snapshots");
    assert!(output.exit_status().is_some());
}

#[tokio::test]
async fn attachment_replay_failure_does_not_stop_a_running_native_root() {
    let mut session = fixture_session("root-running", false, None).await;
    let output = session.output_handle();
    let mut changes = output.subscribe();
    tokio::time::timeout(Duration::from_secs(5), async {
        // The test harness can emit a banner before the fixture starts.
        // Wait for the fixture's last write before truncating the replay.
        loop {
            let replay = output.read(0, 1024).await.unwrap();
            if replay
                .text
                .split_once("fixture-child:")
                .is_some_and(|(_, line)| line.contains('\n'))
            {
                break;
            }
            changes.changed().await.unwrap();
        }
    })
    .await
    .unwrap();
    std::fs::OpenOptions::new()
        .write(true)
        .open(output.replay_path().unwrap())
        .unwrap()
        .set_len(0)
        .unwrap();
    let mut tail = output.tail(output.attach().unwrap(), 0);
    assert!(matches!(
        tail.recv().await,
        Some(super::SessionEvent::ReplayInfo(_))
    ));
    let Some(super::SessionEvent::ReadFailure(error)) = tail.recv().await else {
        panic!("read failure expected");
    };
    assert!(error.known_terminal.is_none());
    tokio::time::sleep(Duration::from_millis(100)).await;
    assert!(!session.has_exited().await.unwrap());
    assert!(output.state().terminal.is_none());
    session.terminate().await.unwrap();
    output.cancel_capture();
    output.join_capture().await;
    drop(tail);
    output.cleanup().await.unwrap();
}

// Reusing the test executable keeps native tests independent of Python, ping,
// shell echo builtins, and the particular shell's background-process behavior.
#[test]
#[ignore = "subprocess fixture; invoked by lifecycle tests"]
fn native_fixture() {
    let role = std::env::var(ROLE).unwrap();
    if role == "child-silent" || role == "child-output" {
        let start = Instant::now();
        if role == "child-output" {
            std::thread::sleep(Duration::from_millis(600));
            while start.elapsed() < Duration::from_secs(15) {
                if writeln!(std::io::stdout(), "child-tail")
                    .and_then(|()| std::io::stdout().flush())
                    .is_err()
                {
                    break;
                }
                std::thread::sleep(Duration::from_millis(100));
            }
        } else {
            std::thread::sleep(Duration::from_secs(15));
        }
        std::process::exit(0);
    }
    if role == "exit259" {
        std::process::exit(259);
    }
    let mut child = Command::new(std::env::current_exe().unwrap());
    child
        .args(["--exact", FIXTURE, "--ignored", "--nocapture"])
        .env(
            ROLE,
            if role == "root-output" {
                "child-output"
            } else {
                "child-silent"
            },
        )
        .stdin(Stdio::null())
        .stderr(Stdio::null());
    if role == "root-output" {
        child.stdout(Stdio::inherit());
    } else {
        child.stdout(Stdio::null());
    }
    #[cfg(windows)]
    if role != "root-output" {
        use std::os::windows::process::CommandExt;
        child.creation_flags(windows_sys::Win32::System::Threading::DETACHED_PROCESS);
    }
    let child = child.spawn().unwrap();
    println!("fixture-child:{}", child.id());
    std::io::stdout().flush().unwrap();
    if role == "root-running" {
        std::thread::sleep(Duration::from_secs(15));
    }
    std::process::exit(17);
}

struct BackgroundChild(u32);
impl BackgroundChild {
    fn alive(&self) -> bool {
        #[cfg(unix)]
        {
            nix::sys::signal::kill(nix::unistd::Pid::from_raw(self.0 as i32), None).is_ok()
        }
        #[cfg(windows)]
        {
            use windows_sys::Win32::Foundation::{CloseHandle, WAIT_TIMEOUT};
            use windows_sys::Win32::System::Threading::{
                OpenProcess, PROCESS_SYNCHRONIZE, WaitForSingleObject,
            };
            let handle = unsafe { OpenProcess(PROCESS_SYNCHRONIZE, 0, self.0) };
            if handle.is_null() {
                return false;
            }
            let alive = unsafe { WaitForSingleObject(handle, 0) } == WAIT_TIMEOUT;
            unsafe {
                CloseHandle(handle);
            }
            alive
        }
    }
}
impl Drop for BackgroundChild {
    fn drop(&mut self) {
        #[cfg(unix)]
        {
            let _ = nix::sys::signal::kill(
                nix::unistd::Pid::from_raw(self.0 as i32),
                nix::sys::signal::Signal::SIGKILL,
            );
        }
        #[cfg(windows)]
        {
            use windows_sys::Win32::Foundation::CloseHandle;
            use windows_sys::Win32::System::Threading::{
                OpenProcess, PROCESS_SYNCHRONIZE, PROCESS_TERMINATE, TerminateProcess,
                WaitForSingleObject,
            };
            let handle = unsafe { OpenProcess(PROCESS_TERMINATE | PROCESS_SYNCHRONIZE, 0, self.0) };
            if !handle.is_null() {
                unsafe {
                    TerminateProcess(handle, 1);
                    WaitForSingleObject(handle, 3000);
                    CloseHandle(handle);
                }
            }
        }
    }
}

async fn fixture_session(
    role: &str,
    tty: bool,
    backend: Option<crate::config::WindowsPtyBackendOverride>,
) -> super::LiveSession {
    let executable = std::env::current_exe().unwrap();
    let mut environment = ProcessEnvironment::capture_current();
    environment.set_var(ROLE, Some(role.into()));
    let command = SpawnCommand::from_argv(&[
        executable.to_string_lossy().into_owned(),
        "--exact".into(),
        FIXTURE.into(),
        "--ignored".into(),
        "--nocapture".into(),
    ])
    .unwrap();
    super::spawn::spawn_with_windows_pty_backend_override(
        &command,
        executable.parent().unwrap(),
        tty,
        backend,
        &environment,
        &super::spawn::test_replay_root(),
    )
    .unwrap()
}

async fn check_normal_completion(
    role: &str,
    tty: bool,
    backend: Option<crate::config::WindowsPtyBackendOverride>,
) {
    let start = Instant::now();
    let mut session = fixture_session(role, tty, backend).await;
    let capture = session.output_handle();
    assert!(capture.wait_finished(Duration::from_secs(8)).await);
    let text = session.read_available().await.unwrap();
    assert_eq!(
        capture.exit_status(),
        Some(SessionExit::Exited(17)),
        "backend={backend:?} output={text:?}"
    );
    let pid = text
        .split("fixture-child:")
        .nth(1)
        .unwrap_or_else(|| panic!("backend={backend:?} output={text:?}"))
        .split(|ch: char| !ch.is_ascii_digit())
        .next()
        .unwrap()
        .parse()
        .unwrap();
    let child = BackgroundChild(pid);
    assert_eq!(capture.exit_status(), Some(SessionExit::Exited(17)));
    if role == "root-output" {
        assert!(text.contains("child-tail"), "late output missing: {text:?}");
        assert!(start.elapsed() >= Duration::from_millis(2800));
        assert!(start.elapsed() < Duration::from_secs(7));
    } else if !tty && cfg!(unix) {
        assert!(
            start.elapsed() < Duration::from_secs(2),
            "true EOF should not wait for grace"
        );
    }
    // A normal result and even an explicit late stop cannot reacquire the
    // already-reaped root's identity to sweep its descendants.
    if role == "root-silent" {
        assert!(child.alive());
    }
    capture.stop_process().await.unwrap();
    drop(session);
    capture.join_capture().await;
    if role == "root-silent" {
        assert!(child.alive());
    }
}

#[tokio::test]
async fn normal_nonzero_completion_preserves_redirected_background_child() {
    check_normal_completion("root-silent", false, None).await;
}

#[tokio::test]
async fn late_child_output_has_a_fixed_drain_then_releases_the_reader() {
    check_normal_completion("root-output", false, None).await;
}

#[cfg(windows)]
async fn check_windows_pty(backend: crate::config::WindowsPtyBackendOverride) {
    if super::supports_pty_with_override(Some(backend)) {
        check_normal_completion("root-silent", true, Some(backend)).await;
        check_normal_completion("root-output", true, Some(backend)).await;
    } else {
        eprintln!("native lifecycle backend {backend:?} unavailable; not validated on this host");
    }
}

#[cfg(windows)]
#[tokio::test]
async fn windows_conpty_preserves_the_root_result_and_normal_background_child() {
    check_windows_pty(crate::config::WindowsPtyBackendOverride::PortablePty).await;
}

#[cfg(all(windows, feature = "winpty"))]
#[tokio::test]
async fn windows_winpty_preserves_the_root_result_and_normal_background_child() {
    check_windows_pty(crate::config::WindowsPtyBackendOverride::Winpty).await;
}

#[cfg(windows)]
#[tokio::test]
async fn windows_signaled_process_with_exit259_is_not_still_running() {
    let session = fixture_session("exit259", false, None).await;
    let capture = session.output_handle();
    assert!(capture.wait_finished(Duration::from_secs(5)).await);
    assert_eq!(capture.exit_status(), Some(SessionExit::Exited(259)));
}

#[cfg(windows)]
#[tokio::test]
async fn windows_native_stop_waits_for_root_and_external_child_without_taskkill() {
    let mut session = fixture_session("root-running", false, None).await;
    let capture = session.output_handle();
    let mut changes = capture.subscribe();
    let child = tokio::time::timeout(Duration::from_secs(3), async {
        loop {
            let text = session.read_available().await.unwrap();
            if let Some(pid) = text.split("fixture-child:").nth(1) {
                break BackgroundChild(
                    pid.split(|ch: char| !ch.is_ascii_digit())
                        .next()
                        .unwrap()
                        .parse()
                        .unwrap(),
                );
            }
            changes.changed().await.unwrap();
        }
    })
    .await
    .unwrap();
    assert!(child.alive());
    assert!(!session.has_exited().await.unwrap());
    capture.stop_process().await.unwrap();
    assert!(!child.alive());
    assert!(session.has_exited().await.unwrap());
    capture.stop_process().await.unwrap();
    assert!(capture.wait_finished(Duration::from_secs(5)).await);
}
