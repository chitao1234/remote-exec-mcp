#[cfg(unix)]
use std::time::Duration;

#[cfg(not(unix))]
pub(super) enum ChildStatus {
    Running,
    Exited(Option<i32>),
}

pub(crate) enum SessionChild {
    Pty(PtySession),
    #[cfg(all(windows, feature = "winpty"))]
    Winpty(std::sync::Arc<super::super::winpty::WinptySession>),
    Pipe(Box<std::process::Child>),
}

pub struct PtySession {
    pub child: Box<dyn portable_pty::Child + Send>,
    pub master: Box<dyn portable_pty::MasterPty + Send>,
}

#[cfg(unix)]
fn terminate_unix_group(pid: u32) {
    use nix::sys::signal::{Signal, killpg};
    use nix::unistd::Pid;

    let pgid = Pid::from_raw(pid as i32);
    if killpg(pgid, Signal::SIGTERM) == Err(nix::errno::Errno::ESRCH) {
        return;
    }
    std::thread::sleep(Duration::from_millis(50));
    let _ = killpg(pgid, Signal::SIGKILL);
}

#[cfg(unix)]
fn terminate_unix_process_group(child: &mut std::process::Child) -> anyhow::Result<()> {
    // The exit waiter may have reaped the leader already. The group remains
    // ours while descendants keep the session's output handles open.
    terminate_unix_group(child.id());
    Ok(())
}

#[cfg(not(unix))]
type StopAction = Box<dyn FnMut() -> anyhow::Result<()> + Send>;

#[cfg(not(unix))]
#[derive(Clone)]
pub(super) struct SessionStopper(std::sync::Arc<std::sync::Mutex<StopAction>>);
#[cfg(unix)]
#[derive(Clone)]
pub(super) struct SessionStopper(Option<u32>);

impl SessionStopper {
    #[cfg(not(unix))]
    pub(super) fn stop(&self) -> anyhow::Result<()> {
        self.0.lock().unwrap_or_else(|p| p.into_inner())()
    }

    #[cfg(unix)]
    pub(super) async fn stop(&self) -> anyhow::Result<()> {
        use nix::sys::signal::{Signal, killpg};
        use nix::unistd::Pid;

        let Some(pid) = self.0 else {
            return Ok(());
        };
        let pgid = Pid::from_raw(pid as i32);
        if killpg(pgid, Signal::SIGTERM) != Err(nix::errno::Errno::ESRCH) {
            tokio::time::sleep(Duration::from_millis(50)).await;
            let _ = killpg(pgid, Signal::SIGKILL);
        }
        Ok(())
    }
}

impl SessionChild {
    pub(super) fn stopper(&self) -> SessionStopper {
        #[cfg(unix)]
        return SessionStopper(self.process_id());
        #[cfg(not(unix))]
        let stop: StopAction = match self {
            Self::Pty(pty) => {
                let mut killer = pty.child.clone_killer();
                Box::new(move || killer.kill().map_err(Into::into))
            }
            #[cfg(all(windows, feature = "winpty"))]
            Self::Winpty(pty) => {
                let pty = pty.clone();
                Box::new(move || pty.terminate())
            }
            Self::Pipe(child) => {
                let pid = child.id();
                Box::new(move || {
                    let status = std::process::Command::new("taskkill.exe")
                        .args(["/PID", &pid.to_string(), "/T", "/F"])
                        .status()?;
                    anyhow::ensure!(status.success(), "taskkill failed for exec session");
                    Ok(())
                })
            }
        };
        #[cfg(not(unix))]
        SessionStopper(std::sync::Arc::new(std::sync::Mutex::new(stop)))
    }
    pub(super) fn process_id(&self) -> Option<u32> {
        match self {
            SessionChild::Pty(pty) => pty.child.process_id(),
            #[cfg(all(windows, feature = "winpty"))]
            SessionChild::Winpty(pty) => Some(pty.process_id()),
            SessionChild::Pipe(child) => Some(child.id()),
        }
    }

    #[cfg(not(unix))]
    pub(super) fn try_wait_status(&mut self) -> anyhow::Result<ChildStatus> {
        match self {
            SessionChild::Pty(pty) => Ok(match pty.child.try_wait()? {
                Some(status) => ChildStatus::Exited(Some(status.exit_code() as i32)),
                None => ChildStatus::Running,
            }),
            #[cfg(all(windows, feature = "winpty"))]
            SessionChild::Winpty(pty) => Ok(match pty.try_wait()? {
                Some(status) => ChildStatus::Exited(Some(status)),
                None => ChildStatus::Running,
            }),
            SessionChild::Pipe(child) => Ok(match child.try_wait()? {
                Some(status) => ChildStatus::Exited(status.code()),
                None => ChildStatus::Running,
            }),
        }
    }

    pub(super) fn terminate(&mut self) -> anyhow::Result<()> {
        match self {
            SessionChild::Pty(pty) => {
                #[cfg(unix)]
                {
                    if let Some(pid) = pty.child.process_id() {
                        terminate_unix_group(pid);
                    } else {
                        let _ = pty.child.kill();
                    }
                }
                #[cfg(not(unix))]
                {
                    let _ = pty.child.kill();
                    let _ = pty.child.try_wait()?;
                }
            }
            #[cfg(all(windows, feature = "winpty"))]
            SessionChild::Winpty(pty) => {
                let _ = pty.terminate();
            }
            SessionChild::Pipe(child) => {
                #[cfg(unix)]
                {
                    terminate_unix_process_group(child)?;
                }
                #[cfg(not(unix))]
                {
                    let _ = child.kill();
                    let _ = child.try_wait()?;
                }
            }
        }

        Ok(())
    }

    pub(super) fn resize_pty(
        &mut self,
        size: remote_exec_proto::rpc::ExecPtySize,
    ) -> anyhow::Result<()> {
        anyhow::ensure!(
            size.rows > 0 && size.cols > 0,
            "PTY rows and cols must be greater than zero"
        );
        match self {
            SessionChild::Pty(pty) => pty.master.resize(portable_pty::PtySize {
                rows: size.rows,
                cols: size.cols,
                pixel_width: 0,
                pixel_height: 0,
            }),
            #[cfg(all(windows, feature = "winpty"))]
            SessionChild::Winpty(pty) => pty.resize(size),
            SessionChild::Pipe(_) => anyhow::bail!("PTY resize requires a tty session"),
        }
    }
}
