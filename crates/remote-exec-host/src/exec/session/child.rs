use std::io::Write;
#[cfg(unix)]
use std::time::{Duration, Instant};

#[cfg(not(unix))]
pub(super) enum ChildStatus {
    Running,
    Exited(Option<i32>),
}

pub(crate) enum SessionChild {
    Pty(PtySession),
    #[cfg(all(windows, feature = "winpty"))]
    Winpty(super::super::winpty::WinptySession),
    Pipe(Box<std::process::Child>),
}

pub struct PtySession {
    pub child: Box<dyn portable_pty::Child + Send>,
    pub master: Box<dyn portable_pty::MasterPty + Send>,
    pub writer: Box<dyn Write + Send>,
}

#[cfg(unix)]
fn terminate_unix_group(pid: u32) {
    use nix::sys::signal::{Signal, killpg};
    use nix::unistd::Pid;

    let pgid = Pid::from_raw(pid as i32);
    let _ = killpg(pgid, Signal::SIGTERM);
    std::thread::sleep(Duration::from_millis(50));
    let _ = killpg(pgid, Signal::SIGKILL);
}

#[cfg(unix)]
fn child_reaped_or_exited(child: &mut std::process::Child) -> bool {
    match child.try_wait() {
        Ok(Some(_)) => true,
        Ok(None) => false,
        // The waiter thread owns the reap; ECHILD means it already did.
        Err(_) => true,
    }
}

#[cfg(unix)]
fn terminate_unix_process_group(child: &mut std::process::Child) -> anyhow::Result<()> {
    use nix::sys::signal::{Signal, killpg};
    use nix::unistd::Pid;

    if child_reaped_or_exited(child) {
        return Ok(());
    }

    let pgid = Pid::from_raw(child.id() as i32);
    let _ = killpg(pgid, Signal::SIGTERM);
    let deadline = Instant::now() + Duration::from_millis(250);
    while Instant::now() < deadline {
        if child_reaped_or_exited(child) {
            return Ok(());
        }
        std::thread::sleep(Duration::from_millis(10));
    }

    let _ = killpg(pgid, Signal::SIGKILL);
    let _ = child.wait();
    Ok(())
}

impl SessionChild {
    pub(super) fn process_id(&self) -> Option<u32> {
        match self {
            SessionChild::Pty(pty) => pty.child.process_id(),
            #[cfg(all(windows, feature = "winpty"))]
            SessionChild::Winpty(_) => None,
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
