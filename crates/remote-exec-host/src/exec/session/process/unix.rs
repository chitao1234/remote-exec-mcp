use std::sync::Mutex as StdMutex;
use std::time::Duration;

use super::super::output_pump::SessionExit;
use super::{ExitResult, SessionChild, SessionProcess, wait_error};

impl SessionChild {
    fn process_id(&self) -> Option<u32> {
        match self {
            SessionChild::Pty(pty) => pty.child.process_id(),
            SessionChild::Pipe(child) => Some(child.id()),
        }
    }
}

pub(super) struct ProcessState {
    pid: nix::unistd::Pid,
    changes: StdMutex<Option<tokio::signal::unix::Signal>>,
}

impl ProcessState {
    pub(super) fn new(child: &SessionChild) -> anyhow::Result<Self> {
        let pid = nix::unistd::Pid::from_raw(
            child
                .process_id()
                .ok_or_else(|| anyhow::anyhow!("missing exec process identity"))?
                as i32,
        );
        let changes = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::child())?;
        Ok(Self {
            pid,
            changes: StdMutex::new(Some(changes)),
        })
    }
}

impl SessionProcess {
    pub(in crate::exec::session) fn has_pending_stop(&self) -> bool {
        false
    }

    pub(super) async fn wait_native(&self) -> ExitResult {
        use nix::sys::wait::{WaitPidFlag, WaitStatus, waitpid};
        let mut changes = self
            .native
            .changes
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take()
            .expect("one native exit observer");
        loop {
            {
                let _gate = self.gate.lock().await;
                let result = match waitpid(self.native.pid, Some(WaitPidFlag::WNOHANG)) {
                    Ok(WaitStatus::Exited(_, code)) => Some(Ok(SessionExit::Exited(code))),
                    Ok(WaitStatus::Signaled(_, signal, _)) => {
                        Some(Ok(SessionExit::Signaled(signal as i32)))
                    }
                    Ok(WaitStatus::StillAlive) => None,
                    Err(nix::errno::Errno::EINTR) => continue,
                    Err(error) => {
                        let io_error = std::io::Error::from_raw_os_error(error as i32);
                        Some(Err(super::wait_io_error(
                            format!("waitpid for exec pid {} failed", self.native.pid.as_raw()),
                            io_error,
                        )))
                    }
                    Ok(_) => None,
                };
                if let Some(result) = result {
                    // Publication and removal of signal rights share the gate.
                    self.exit.send_replace(Some(result.clone()));
                    return result;
                }
            }
            if changes.recv().await.is_none() {
                return Err(wait_error(format!(
                    "SIGCHLD stream ended while waiting for exec pid {}",
                    self.native.pid.as_raw()
                )));
            }
        }
    }

    // The caller holds the same gate as waitpid, retaining signal rights.
    pub(super) fn interrupt_native(&self) -> bool {
        use nix::sys::signal::{Signal, killpg};
        match killpg(self.native.pid, Signal::SIGINT) {
            Ok(()) => true,
            Err(nix::errno::Errno::ESRCH) => false,
            Err(error) => {
                tracing::warn!(%error, pid = self.native.pid.as_raw(), "sending SIGINT failed");
                false
            }
        }
    }

    pub(super) async fn stop_native(&self) -> anyhow::Result<()> {
        use nix::sys::signal::{Signal, killpg};
        match killpg(self.native.pid, Signal::SIGTERM) {
            Ok(()) => {
                tokio::time::sleep(Duration::from_millis(50)).await;
                if let Err(error) = killpg(self.native.pid, Signal::SIGKILL) {
                    if !matches!(error, nix::errno::Errno::ESRCH | nix::errno::Errno::EPERM) {
                        return Err(anyhow::Error::new(error).context(format!(
                            "killpg(SIGKILL) for exec pid {}",
                            self.native.pid.as_raw()
                        )));
                    }
                }
            }
            Err(nix::errno::Errno::ESRCH) => {}
            Err(error) => {
                return Err(anyhow::Error::new(error).context(format!(
                    "killpg(SIGTERM) for exec pid {}",
                    self.native.pid.as_raw()
                )));
            }
        }
        Ok(())
    }
}

/// Until a spawned root is installed in SessionProcess, the launch path owns
/// failure cleanup. It never waits for output EOF or hands out an unowned PID.
pub(in crate::exec::session) struct LaunchGuard {
    pid: Option<nix::unistd::Pid>,
}

impl LaunchGuard {
    pub(in crate::exec::session) fn new(child: &SessionChild) -> anyhow::Result<Self> {
        Ok(Self {
            pid: child
                .process_id()
                .map(|pid| nix::unistd::Pid::from_raw(pid as i32)),
        })
    }

    pub(in crate::exec::session) fn installed(&mut self) {
        let _ = self.pid.take();
    }
}

impl Drop for LaunchGuard {
    fn drop(&mut self) {
        if let Some(pid) = self.pid.take() {
            if let Err(error) = nix::sys::signal::killpg(pid, nix::sys::signal::Signal::SIGKILL) {
                if !matches!(error, nix::errno::Errno::ESRCH | nix::errno::Errno::EPERM) {
                    tracing::warn!(%error, pid = pid.as_raw(), "failed launch killpg(SIGKILL) failed");
                }
            }
            if let Err(error) = nix::sys::wait::waitpid(pid, None) {
                tracing::warn!(%error, pid = pid.as_raw(), "failed launch waitpid failed");
            }
        }
    }
}
