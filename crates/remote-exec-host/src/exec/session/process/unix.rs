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
        let mut changes = self
            .native
            .changes
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take()
            .expect("one native exit observer");
        let mut exit = self.subscribe();
        loop {
            {
                let _gate = self.gate.lock().await;
                if let Some(result) = self.result().or_else(|| self.poll_native_exit()) {
                    return result;
                }
            }
            tokio::select! {
                _ = exit.changed() => {}
                signal = changes.recv() => {
                    if signal.is_none() {
                        return Err(wait_error(format!(
                            "SIGCHLD stream ended while waiting for exec pid {}",
                            self.native.pid.as_raw()
                        )));
                    }
                }
            }
        }
    }

    // The caller holds the gate and has checked for an existing exit result.
    fn poll_native_exit(&self) -> Option<ExitResult> {
        use nix::sys::wait::{WaitPidFlag, WaitStatus, waitpid};
        let result = loop {
            match waitpid(self.native.pid, Some(WaitPidFlag::WNOHANG)) {
                Ok(WaitStatus::Exited(_, code)) => break Ok(SessionExit::Exited(code)),
                Ok(WaitStatus::Signaled(_, signal, _)) => {
                    break Ok(SessionExit::Signaled(signal as i32));
                }
                Ok(_) => return None,
                Err(nix::errno::Errno::EINTR) => continue,
                Err(error) => {
                    let io_error = std::io::Error::from_raw_os_error(error as i32);
                    break Err(super::wait_io_error(
                        format!("waitpid for exec pid {} failed", self.native.pid.as_raw()),
                        io_error,
                    ));
                }
            }
        };
        // Publish while we still hold the gate that protects signal rights.
        self.exit.send_replace(Some(result.clone()));
        Some(result)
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
        use nix::sys::signal::{Signal, kill, killpg};
        let signal_group = |signal| match killpg(self.native.pid, signal) {
            // The gate keeps the root PID owned even when its group is gone.
            Err(nix::errno::Errno::ESRCH) => kill(self.native.pid, signal),
            result => result,
        };
        let (signal, error) = match signal_group(Signal::SIGTERM) {
            Ok(()) => {
                tokio::time::sleep(Duration::from_millis(50)).await;
                match signal_group(Signal::SIGKILL) {
                    Ok(()) => return Ok(()),
                    Err(error) => (Signal::SIGKILL, error),
                }
            }
            Err(error) => (Signal::SIGTERM, error),
        };
        // Darwin can return EPERM for a group whose leader is already a
        // zombie. Reconcile signal failures with the real wait status.
        if matches!(self.poll_native_exit(), Some(Ok(_))) {
            return Ok(());
        }
        Err(anyhow::Error::new(error).context(format!(
            "sending {signal} to exec process group for pid {}",
            self.native.pid.as_raw()
        )))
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
