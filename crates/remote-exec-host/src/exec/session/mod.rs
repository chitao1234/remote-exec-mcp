mod capability;
mod child;
mod environment;
#[cfg(all(test, any(unix, windows)))]
mod lifecycle_tests;
mod live;
pub(crate) mod output_pump;
mod process;
mod pty_filter;
pub(crate) mod reader;
mod session_tail;
mod spawn;
#[cfg(all(windows, feature = "winpty"))]
pub(crate) use spawn::spawn_utf8_output_reader;
#[cfg(windows)]
mod windows;

pub use capability::{
    supports_pty, supports_pty_for_mode, supports_pty_with_override, validate_pty_mode,
    windows_pty_backend_override_for_mode,
};
pub use spawn::SpawnCommand;
#[cfg(windows)]
pub use spawn::windows_pty_debug_report;
#[allow(unused_imports, reason = "shared with exec tests")]
pub(crate) use spawn::{spawn, spawn_with_windows_pty_backend_override};
#[cfg(test)]
pub(crate) use spawn::{spawn_test_session, test_replay_log};

pub use child::PtySession;
pub use live::LiveSession;
pub use output_pump::{
    OutputState, ReplaySnapshot, SessionAttachment, SessionCreationInterest, SessionExit,
    SessionOutput,
};
pub use session_tail::{SessionEvent, SessionTail, SessionTerminal};

#[cfg(windows)]
use capability::portable_pty_probe;
#[cfg(all(windows, feature = "winpty"))]
pub(super) use child::SessionChild;
#[cfg(all(windows, feature = "winpty"))]
use live::new_winpty_live_session;
#[cfg(windows)]
use spawn::spawn_pty;

#[cfg(test)]
mod tests {
    use std::process::Command;
    use std::process::Stdio;
    use std::time::Duration;

    use tokio::sync::mpsc::channel;

    use crate::config::PtyMode;

    #[cfg(all(windows, not(feature = "winpty")))]
    use super::capability::validate_pty_mode;
    use super::capability::{supports_pty_for_mode, windows_pty_backend_override_for_mode};
    use super::child::SessionChild;
    use super::live::{LiveSession, new_live_session};

    #[cfg(unix)]
    const TEST_SHELL: &str = "/bin/sh";
    #[cfg(windows)]
    const TEST_SHELL: &str = "cmd.exe";

    #[test]
    fn pty_mode_none_disables_tty_support() {
        assert!(!supports_pty_for_mode(PtyMode::None));
    }

    #[test]
    fn pty_mode_auto_has_no_forced_windows_override() {
        assert_eq!(
            windows_pty_backend_override_for_mode(PtyMode::Auto).unwrap(),
            None
        );
    }

    #[cfg(not(windows))]
    #[test]
    fn forcing_windows_pty_backend_is_rejected_on_non_windows_hosts() {
        assert!(windows_pty_backend_override_for_mode(PtyMode::Conpty).is_err());
        assert!(windows_pty_backend_override_for_mode(PtyMode::Winpty).is_err());
    }

    #[cfg(all(windows, not(feature = "winpty")))]
    #[test]
    fn winpty_mode_is_unavailable_when_the_feature_is_disabled() {
        assert!(!supports_pty_for_mode(PtyMode::Winpty));
        assert!(validate_pty_mode(PtyMode::Winpty).is_err());
    }

    async fn finished_pipe_session(
        receiver: tokio::sync::mpsc::Receiver<super::output_pump::CaptureResult>,
    ) -> LiveSession {
        let mut command = Command::new(TEST_SHELL);
        #[cfg(unix)]
        command.args(["-c", "exit 0"]);
        #[cfg(windows)]
        command.args(["/D", "/C", "exit 0"]);
        command.stdin(Stdio::null());
        command.stdout(Stdio::null());
        command.stderr(Stdio::null());

        let child = command.spawn().expect("test child should spawn");
        let mut session = new_live_session(
            false,
            SessionChild::Pipe(Box::new(child)),
            super::output_pump::SessionWriter::Closed,
            receiver,
            super::test_replay_log(),
            || Ok(None),
        )
        .unwrap();
        session.exit_code = Some(0);
        session
    }

    #[tokio::test]
    async fn pump_captures_short_lived_pipe_output() {
        #[cfg(unix)]
        let cmd = vec![
            TEST_SHELL.to_string(),
            "-c".to_string(),
            "printf hello".to_string(),
        ];
        #[cfg(windows)]
        let cmd = vec![
            TEST_SHELL.to_string(),
            "/D".to_string(),
            "/C".to_string(),
            "echo|set /p=hello".to_string(),
        ];
        let tempdir = tempfile::tempdir().expect("tempdir");
        let mut session = super::spawn_test_session(
            &cmd,
            tempdir.path(),
            false,
            &crate::config::ProcessEnvironment::capture_current(),
        )
        .expect("session should spawn");

        tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                let output = session.read_available().await.expect("read");
                if output.contains("hello") {
                    break;
                }
                if session.output_closed() {
                    panic!("pump finished without capturing output");
                }
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
        })
        .await
        .expect("pump should capture output");
    }

    #[cfg(unix)]
    fn descendant_pid(output: &str) -> nix::unistd::Pid {
        let raw_pid = output
            .trim()
            .strip_prefix("ready:")
            .expect("ready output should include descendant pid")
            .parse::<i32>()
            .expect("descendant pid should parse");
        nix::unistd::Pid::from_raw(raw_pid)
    }

    #[cfg(unix)]
    async fn wait_until_process_exits(pid: nix::unistd::Pid) {
        tokio::time::timeout(Duration::from_secs(2), async {
            loop {
                match nix::sys::signal::kill(pid, None) {
                    Err(nix::errno::Errno::ESRCH) => return,
                    Ok(()) | Err(_) => tokio::time::sleep(Duration::from_millis(25)).await,
                }
            }
        })
        .await
        .expect("descendant process should exit");
    }

    #[tokio::test]
    async fn capture_keeps_delayed_pipe_output_after_exit() {
        let (sender, receiver) = channel(64);
        let mut session = finished_pipe_session(receiver).await;

        tokio::spawn(async move {
            tokio::time::sleep(Duration::from_millis(150)).await;
            sender
                .send(Ok("delayed ".to_string()))
                .await
                .expect("first delayed chunk");
            tokio::time::sleep(Duration::from_millis(50)).await;
            sender
                .send(Ok("tail".to_string()))
                .await
                .expect("second delayed chunk");
        });

        let capture = session.output_handle();
        capture.report_exit(super::SessionExit::Exited(0));
        assert!(capture.wait_finished(Duration::from_secs(5)).await);
        let output = session.read_available().await.expect("captured output");

        assert_eq!(output, "delayed tail");
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn exec_session_termination_kills_pipe_process_group_descendants() {
        use std::time::Duration;

        use crate::config::ProcessEnvironment;

        let tempdir = tempfile::tempdir().expect("tempdir");
        let script = "child=''; trap 'kill \"$child\" 2>/dev/null; wait \"$child\" 2>/dev/null; exit 0' TERM; (trap 'exit 0' TERM; while :; do sleep 1; done) & child=$!; echo ready:$child; while :; do sleep 1; done";
        let cmd = vec![TEST_SHELL.to_string(), "-c".to_string(), script.to_string()];

        let mut session = super::spawn::spawn_test_session(
            &cmd,
            tempdir.path(),
            false,
            &ProcessEnvironment::capture_current(),
        )
        .expect("session should spawn");

        let output = session
            .wait_for_output(Duration::from_secs(2))
            .await
            .expect("wait should succeed");
        let pid = match output {
            super::live::OutputWait::Chunk(chunk) => descendant_pid(&chunk),
            _ => panic!("expected ready output"),
        };

        session.terminate().await.expect("terminate should succeed");
        wait_until_process_exits(pid).await;
    }

    #[cfg(unix)]
    #[tokio::test]
    async fn live_session_drop_kills_pipe_process_group_descendants() {
        use std::time::Duration;

        use crate::config::ProcessEnvironment;

        let tempdir = tempfile::tempdir().expect("tempdir");
        let script = "child=''; trap 'kill \"$child\" 2>/dev/null; wait \"$child\" 2>/dev/null; exit 0' TERM; (trap 'exit 0' TERM; while :; do sleep 1; done) & child=$!; echo ready:$child; while :; do sleep 1; done";
        let cmd = vec![TEST_SHELL.to_string(), "-c".to_string(), script.to_string()];

        let mut session = super::spawn::spawn_test_session(
            &cmd,
            tempdir.path(),
            false,
            &ProcessEnvironment::capture_current(),
        )
        .expect("session should spawn");

        let output = session
            .wait_for_output(Duration::from_secs(2))
            .await
            .expect("wait should succeed");
        let pid = match output {
            super::live::OutputWait::Chunk(chunk) => descendant_pid(&chunk),
            _ => panic!("expected ready output"),
        };

        drop(session);
        wait_until_process_exits(pid).await;
    }
}
