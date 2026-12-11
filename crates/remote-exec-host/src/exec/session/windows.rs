use anyhow::Context;
#[cfg(feature = "winpty")]
use std::collections::BTreeMap;
#[cfg(feature = "winpty")]
use std::ffi::OsString;
use std::path::Path;

use anyhow::bail;
#[cfg(feature = "winpty")]
use winptyrs::EnvBlock;

use crate::config::{ProcessEnvironment, WindowsPtyBackendOverride};
use crate::exec::replay_root::ReplayRoot;

#[cfg(feature = "winpty")]
use super::output_pump::SessionWriter;
use super::{LiveSession, SpawnCommand, portable_pty_probe, spawn_pty};
#[cfg(feature = "winpty")]
use super::{SessionChild, new_winpty_live_session};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum PtyBackend {
    PortablePty,
    Winpty,
}

pub(super) fn select_pty_backend_with(
    portable_probe: impl FnOnce() -> anyhow::Result<()>,
    winpty_probe: impl FnOnce() -> anyhow::Result<()>,
) -> Option<PtyBackend> {
    if portable_probe().is_ok() {
        return Some(PtyBackend::PortablePty);
    }
    if winpty_probe().is_ok() {
        return Some(PtyBackend::Winpty);
    }
    None
}

pub(super) fn select_pty_backend_with_override(
    windows_pty_backend_override: Option<WindowsPtyBackendOverride>,
    portable_probe: impl FnOnce() -> anyhow::Result<()>,
    winpty_probe: impl FnOnce() -> anyhow::Result<()>,
) -> Option<PtyBackend> {
    match windows_pty_backend_override {
        Some(WindowsPtyBackendOverride::PortablePty) => {
            portable_probe().ok().map(|_| PtyBackend::PortablePty)
        }
        Some(WindowsPtyBackendOverride::Winpty) => winpty_probe().ok().map(|_| PtyBackend::Winpty),
        None => select_pty_backend_with(portable_probe, winpty_probe),
    }
}

#[cfg(not(feature = "winpty"))]
fn winpty_feature_disabled_message() -> &'static str {
    "winpty backend is not compiled in; enable the `winpty` cargo feature"
}

#[cfg(feature = "winpty")]
fn compiled_winpty_probe() -> anyhow::Result<()> {
    super::super::winpty::supports_winpty()
}

#[cfg(not(feature = "winpty"))]
fn compiled_winpty_probe() -> anyhow::Result<()> {
    bail!("{}", winpty_feature_disabled_message())
}

#[cfg(feature = "winpty")]
fn spawn_compiled_winpty_session(
    cmd: &SpawnCommand,
    cwd: &Path,
    environment: &ProcessEnvironment,
    replay_root: &ReplayRoot,
) -> anyhow::Result<LiveSession> {
    let replay = replay_root
        .open()
        .context("failed to open exec replay log")?;
    let spawned =
        super::super::winpty::spawn_winpty(cmd, cwd, winpty_environment_block(environment))?;
    let (sender, receiver) = tokio::sync::mpsc::channel(super::output_pump::CAPTURE_QUEUE_CHUNKS);
    new_winpty_live_session(
        true,
        SessionChild::Winpty(spawned.session),
        SessionWriter::windows_pty(spawned.writer),
        receiver,
        replay,
        || {
            Ok(Some(super::spawn::capture_source(
                super::spawn_utf8_output_reader(spawned.reader, sender)?,
                spawned.wake,
            )))
        },
    )
}

#[cfg(not(feature = "winpty"))]
fn spawn_compiled_winpty_session(
    cmd: &SpawnCommand,
    cwd: &Path,
    environment: &ProcessEnvironment,
    replay_root: &ReplayRoot,
) -> anyhow::Result<LiveSession> {
    let _ = (cmd, cwd, environment, replay_root);
    bail!("{}", winpty_feature_disabled_message())
}

pub(super) fn supports_pty_with_override(
    windows_pty_backend_override: Option<WindowsPtyBackendOverride>,
) -> bool {
    select_pty_backend_with_override(
        windows_pty_backend_override,
        portable_pty_probe,
        compiled_winpty_probe,
    )
    .is_some()
}

pub(super) fn spawn_tty_session(
    cmd: &SpawnCommand,
    cwd: &Path,
    windows_pty_backend_override: Option<WindowsPtyBackendOverride>,
    environment: &ProcessEnvironment,
    replay_root: &ReplayRoot,
) -> anyhow::Result<LiveSession> {
    match select_pty_backend_with_override(
        windows_pty_backend_override,
        portable_pty_probe,
        compiled_winpty_probe,
    ) {
        Some(PtyBackend::PortablePty) => spawn_pty(cmd, cwd, environment, replay_root),
        Some(PtyBackend::Winpty) => {
            spawn_compiled_winpty_session(cmd, cwd, environment, replay_root)
        }
        None => bail!("tty is not supported on this host"),
    }
}

#[cfg(feature = "winpty")]
fn winpty_environment_block(environment: &ProcessEnvironment) -> EnvBlock {
    let mut env_map = BTreeMap::<String, (String, OsString)>::new();

    for (key, value) in environment.vars() {
        let key_text = key.to_string_lossy().into_owned();
        env_map.insert(key_text.to_ascii_uppercase(), (key_text, value.clone()));
    }

    for key in ["LANG", "LC_CTYPE", "LC_ALL"] {
        env_map.remove(key);
    }

    super::environment::for_each_normalized_pair(environment, |key, value| {
        let key = key.to_string();
        env_map.insert(key.to_ascii_uppercase(), (key, OsString::from(value)));
    });

    EnvBlock::from_pairs(env_map.into_values())
}

#[cfg(test)]
mod diagnostics;

#[cfg(test)]
mod tests {
    #[tokio::test]
    async fn conpty_drains_final_output_and_reports_the_native_exit_status() {
        use super::*;
        use std::time::Duration;
        if !supports_pty_with_override(Some(WindowsPtyBackendOverride::PortablePty)) {
            return;
        }
        let command = SpawnCommand::from_argv(&[
            "cmd.exe".into(),
            "/d".into(),
            "/c".into(),
            "echo conpty-final-output & exit /b 23".into(),
        ])
        .unwrap();
        let mut session = spawn_tty_session(
            &command,
            &std::env::current_dir().unwrap(),
            Some(WindowsPtyBackendOverride::PortablePty),
            &ProcessEnvironment::capture_current(),
            &super::super::spawn::test_replay_root(),
        )
        .unwrap();
        let output = session.output_handle();
        assert!(output.wait_finished(Duration::from_secs(10)).await);
        assert_eq!(output.state().exit_code(), Some(23));
        assert!(
            session
                .read_available()
                .await
                .unwrap()
                .contains("conpty-final-output")
        );
        output.join_capture().await;
    }

    #[cfg(feature = "winpty")]
    #[tokio::test]
    async fn winpty_output_reaches_real_agent_eof_after_final_console_drain() {
        use super::*;
        let command = SpawnCommand::from_argv(&[
            "cmd.exe".into(),
            "/d".into(),
            "/c".into(),
            "echo winpty-final-output".into(),
        ])
        .unwrap();
        let mut session = spawn_compiled_winpty_session(
            &command,
            &std::env::current_dir().unwrap(),
            &ProcessEnvironment::capture_current(),
            &super::super::spawn::test_replay_root(),
        )
        .unwrap();
        let output = session.output_handle();
        assert!(
            output
                .wait_finished(std::time::Duration::from_secs(10))
                .await,
            "winpty must drain its final output and close CONOUT without a capture deadline"
        );
        assert!(
            session
                .read_available()
                .await
                .unwrap()
                .contains("winpty-final-output")
        );
        output.join_capture().await;
    }

    #[cfg(windows)]
    use crate::config::WindowsPtyBackendOverride;

    #[cfg(windows)]
    use super::select_pty_backend_with_override;
    use super::{PtyBackend, select_pty_backend_with};

    #[test]
    fn windows_pty_backend_prefers_portable_pty_when_both_backends_work() {
        assert_eq!(
            select_pty_backend_with(|| Ok(()), || Ok(())),
            Some(PtyBackend::PortablePty)
        );
    }

    #[test]
    fn windows_pty_backend_falls_back_to_winpty_when_portable_pty_is_unavailable() {
        assert_eq!(
            select_pty_backend_with(|| Err(anyhow::anyhow!("conpty unavailable")), || Ok(())),
            Some(PtyBackend::Winpty)
        );
    }

    #[test]
    fn windows_pty_backend_reports_no_support_when_both_backends_fail() {
        assert_eq!(
            select_pty_backend_with(
                || Err(anyhow::anyhow!("conpty unavailable")),
                || Err(anyhow::anyhow!("winpty unavailable"))
            ),
            None
        );
    }

    #[cfg(windows)]
    #[test]
    fn windows_pty_backend_override_forces_winpty_without_probing_portable_pty() {
        assert_eq!(
            select_pty_backend_with_override(
                Some(WindowsPtyBackendOverride::Winpty),
                || panic!("portable-pty probe should not run when winpty is forced"),
                || Ok(())
            ),
            Some(PtyBackend::Winpty)
        );
    }

    #[cfg(windows)]
    #[test]
    fn windows_pty_backend_override_reports_no_support_when_forced_backend_fails() {
        assert_eq!(
            select_pty_backend_with_override(
                Some(WindowsPtyBackendOverride::Winpty),
                || panic!("portable-pty probe should not run when winpty is forced"),
                || Err(anyhow::anyhow!("winpty unavailable"))
            ),
            None
        );
    }
}
