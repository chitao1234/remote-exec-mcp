use std::os::windows::io::{AsHandle, BorrowedHandle, OwnedHandle};
use std::sync::{Arc, Mutex as StdMutex};

use super::super::output_pump::SessionExit;
use super::super::reader::native_wait::NativeWait;
use super::{ExitResult, SessionChild, SessionProcess, wait_error};

impl SessionChild {
    fn with_process_handle<T>(
        &self,
        work: impl FnOnce(BorrowedHandle<'_>) -> T,
    ) -> anyhow::Result<T> {
        Ok(match self {
            Self::Pipe(child) => work(child.as_handle()),
            Self::Pty(pty) => {
                let raw = pty
                    .child
                    .as_raw_handle()
                    .ok_or_else(|| anyhow::anyhow!("PTY process handle unavailable"))?;
                work(unsafe { BorrowedHandle::borrow_raw(raw) })
            }
            #[cfg(feature = "winpty")]
            Self::Winpty(pty) => return pty.with_process_handle(work),
        })
    }

    fn duplicate_process_handle(&self) -> anyhow::Result<OwnedHandle> {
        match self {
            Self::Pipe(child) => Ok(child.as_handle().try_clone_to_owned()?),
            Self::Pty(pty) => {
                let handle = pty
                    .child
                    .as_raw_handle()
                    .ok_or_else(|| anyhow::anyhow!("PTY does not expose its process handle"))?;
                Ok(unsafe { BorrowedHandle::borrow_raw(handle) }.try_clone_to_owned()?)
            }
            #[cfg(feature = "winpty")]
            Self::Winpty(pty) => pty.duplicate_process_handle(),
        }
    }
}

pub(super) struct ProcessState {
    wait: StdMutex<Option<NativeWait>>,
    handle: StdMutex<Option<OwnedHandle>>,
    stop_targets: StdMutex<Option<Vec<OwnedHandle>>>,
}

impl ProcessState {
    pub(super) fn new(child: &SessionChild) -> anyhow::Result<Self> {
        let handle = child.duplicate_process_handle()?;
        let wait = NativeWait::new(handle.try_clone()?)?;
        Ok(Self {
            wait: StdMutex::new(Some(wait)),
            handle: StdMutex::new(Some(handle)),
            stop_targets: StdMutex::new(None),
        })
    }

    fn duplicate_handle(&self) -> std::io::Result<std::os::windows::io::OwnedHandle> {
        self.handle
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .as_ref()
            .ok_or_else(|| std::io::Error::other("exec process handle closed"))?
            .try_clone()
    }

    fn stop_windows(&self) -> anyhow::Result<()> {
        use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
        use windows_sys::Win32::Foundation::{
            ERROR_INVALID_PARAMETER, INVALID_HANDLE_VALUE, WAIT_OBJECT_0,
        };
        use windows_sys::Win32::System::Diagnostics::ToolHelp::{
            CreateToolhelp32Snapshot, PROCESSENTRY32W, Process32FirstW, Process32NextW,
            TH32CS_SNAPPROCESS,
        };
        use windows_sys::Win32::System::Threading::{
            GetProcessId, INFINITE, OpenProcess, PROCESS_SYNCHRONIZE, PROCESS_TERMINATE,
            TerminateProcess, WaitForSingleObject,
        };
        let retained = self
            .stop_targets
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take();
        let targets = match retained {
            Some(targets) => targets,
            None => {
                let root_handle = self.duplicate_handle()?;
                let root = root_handle.as_raw_handle();
                if unsafe { WaitForSingleObject(root, 0) } == WAIT_OBJECT_0 {
                    return Ok(());
                }
                let snapshot = unsafe { CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0) };
                let mut targets = Vec::new();
                if snapshot == INVALID_HANDLE_VALUE {
                    tracing::warn!(error = %std::io::Error::last_os_error(), "exec descendant discovery failed; stopping the owned root");
                } else {
                    let snapshot = unsafe { OwnedHandle::from_raw_handle(snapshot) };
                    let mut entry: PROCESSENTRY32W = unsafe { std::mem::zeroed() };
                    entry.dwSize = std::mem::size_of_val(&entry) as u32;
                    let mut entries = Vec::new();
                    let mut found =
                        unsafe { Process32FirstW(snapshot.as_raw_handle(), &mut entry) };
                    while found != 0 {
                        entries.push((entry.th32ProcessID, entry.th32ParentProcessID));
                        found = unsafe { Process32NextW(snapshot.as_raw_handle(), &mut entry) };
                    }
                    let mut parents = vec![unsafe { GetProcessId(root) }];
                    let mut cursor = 0;
                    while cursor < parents.len() {
                        let parent = parents[cursor];
                        for &(pid, ancestor) in &entries {
                            if ancestor == parent && !parents.contains(&pid) {
                                parents.push(pid);
                                let handle = unsafe {
                                    OpenProcess(PROCESS_TERMINATE | PROCESS_SYNCHRONIZE, 0, pid)
                                };
                                if !handle.is_null() {
                                    targets.push(unsafe { OwnedHandle::from_raw_handle(handle) });
                                } else {
                                    let error = std::io::Error::last_os_error();
                                    if error.raw_os_error() != Some(ERROR_INVALID_PARAMETER as i32)
                                    {
                                        tracing::warn!(%error, pid, "could not control exec descendant during stop");
                                    }
                                }
                            }
                        }
                        cursor += 1;
                    }
                }
                targets.reverse();
                targets.push(root_handle);
                targets
            }
        };
        let mut failure = None;
        for handle in &targets {
            let raw = handle.as_raw_handle();
            if unsafe { WaitForSingleObject(raw, 0) } == WAIT_OBJECT_0 {
                continue;
            }
            if unsafe { TerminateProcess(raw, 1) } == 0 {
                let error = std::io::Error::last_os_error();
                if unsafe { WaitForSingleObject(raw, 0) } != WAIT_OBJECT_0 {
                    let error = anyhow::Error::new(error)
                        .context(format!("TerminateProcess for exec pid {} failed", unsafe {
                            GetProcessId(raw)
                        }));
                    if failure.is_none() {
                        failure = Some(error);
                    } else {
                        tracing::error!(error = %format!("{error:#}"), "secondary exec stop failure");
                    }
                }
            }
        }
        if let Some(error) = failure {
            *self.stop_targets.lock().unwrap_or_else(|p| p.into_inner()) = Some(targets);
            return Err(error);
        }
        for handle in &targets {
            if unsafe { WaitForSingleObject(handle.as_raw_handle(), INFINITE) } != WAIT_OBJECT_0 {
                let error = std::io::Error::last_os_error();
                let pid = unsafe { GetProcessId(handle.as_raw_handle()) };
                *self.stop_targets.lock().unwrap_or_else(|p| p.into_inner()) = Some(targets);
                return Err(anyhow::Error::new(error).context(format!(
                    "WaitForSingleObject for stopped exec pid {pid} failed"
                )));
            }
        }
        Ok(())
    }
}

impl SessionProcess {
    pub(in crate::exec::session) fn has_pending_stop(&self) -> bool {
        self.native
            .stop_targets
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .is_some()
    }

    pub(super) async fn wait_native(&self) -> ExitResult {
        use windows_sys::Win32::System::Threading::{GetExitCodeProcess, GetProcessId};
        let mut wait = self
            .native
            .wait
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take()
            .expect("one native exit observer");
        (&mut wait).await;
        let pid = unsafe { GetProcessId(wait.raw_handle()) };
        let mut code = 0;
        if unsafe { GetExitCodeProcess(wait.raw_handle(), &mut code) } == 0 {
            let cause = std::io::Error::last_os_error();
            Err(super::wait_io_error(
                format!("GetExitCodeProcess for exec pid {pid} failed"),
                cause,
            ))
        } else {
            Ok(SessionExit::Exited(code as i32))
        }
    }

    pub(super) async fn stop_native(self: &Arc<Self>) -> anyhow::Result<()> {
        let process = self.clone();
        tokio::task::spawn_blocking(move || process.native.stop_windows()).await?
    }

    pub(in crate::exec::session) async fn finish_output(self: &Arc<Self>) -> anyhow::Result<bool> {
        #[cfg(feature = "winpty")]
        {
            let winpty = {
                let child = self.child.lock().unwrap_or_else(|p| p.into_inner());
                match child.as_ref() {
                    Some(SessionChild::Winpty(pty)) => Some(pty.clone()),
                    _ => None,
                }
            };
            if let Some(pty) = winpty {
                tokio::task::spawn_blocking(move || pty.finish_output()).await??;
                return Ok(true);
            }
        }
        Ok(false)
    }

    pub(in crate::exec::session) async fn close(self: &Arc<Self>) {
        let child = self.child.lock().unwrap_or_else(|p| p.into_inner()).take();
        self.native
            .handle
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take();
        if let Some(child) = child {
            // ConPTY close may block on old Windows. Capture's output endpoint
            // has already been closed and joined before releasing HPCON.
            let closed = tokio::task::spawn_blocking(move || {
                #[cfg(feature = "winpty")]
                if let SessionChild::Winpty(pty) = &child {
                    pty.close()?;
                }
                drop(child);
                anyhow::Ok(())
            })
            .await;
            if let Err(error) = closed.unwrap_or_else(|error| Err(error.into())) {
                tracing::error!(error = %format!("{error:#}"), "closing exec native resources failed");
            }
        }
    }
}

/// Until a spawned root is installed in SessionProcess, the launch path owns
/// failure cleanup. It never waits for output EOF or hands out an unowned PID.
pub(in crate::exec::session) struct LaunchGuard {
    handle: Option<OwnedHandle>,
}

impl LaunchGuard {
    pub(in crate::exec::session) fn new(child: &SessionChild) -> anyhow::Result<Self> {
        let handle = match child.duplicate_process_handle() {
            Ok(handle) => handle,
            Err(error) => {
                // The borrowed root still belongs to the launch stack even
                // when a duplicate could not be allocated. Avoid a bare-PID
                // fallback and finish this failed launch before unwinding.
                if let Err(cleanup_error) = child.with_process_handle(stop_failed_windows_launch) {
                    tracing::error!(error = %format!("{cleanup_error:#}"), "could not access failed exec launch for cleanup");
                }
                return Err(error);
            }
        };
        Ok(Self {
            handle: Some(handle),
        })
    }

    pub(in crate::exec::session) fn installed(&mut self) {
        let _ = self.handle.take();
    }
}

impl Drop for LaunchGuard {
    fn drop(&mut self) {
        if let Some(handle) = self.handle.take() {
            stop_failed_windows_launch(handle.as_handle());
        }
    }
}

fn stop_failed_windows_launch(handle: BorrowedHandle<'_>) {
    use std::os::windows::io::AsRawHandle;
    use windows_sys::Win32::Foundation::WAIT_OBJECT_0;
    use windows_sys::Win32::System::Threading::{
        GetProcessId, INFINITE, TerminateProcess, WaitForSingleObject,
    };
    let raw = handle.as_raw_handle();
    if unsafe { WaitForSingleObject(raw, 0) } != WAIT_OBJECT_0 {
        let pid = unsafe { GetProcessId(raw) };
        if unsafe { TerminateProcess(raw, 1) } == 0 {
            let error = std::io::Error::last_os_error();
            if unsafe { WaitForSingleObject(raw, 0) } != WAIT_OBJECT_0 {
                tracing::error!(%error, pid, "failed launch TerminateProcess failed");
            }
        }
        if unsafe { WaitForSingleObject(raw, INFINITE) } != WAIT_OBJECT_0 {
            tracing::error!(error = %std::io::Error::last_os_error(), pid, "failed launch WaitForSingleObject failed");
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{process::Command, time::Duration};

    #[tokio::test]
    async fn native_process_wait_publishes_exit_code_and_allows_repeated_stop() {
        let child = Command::new("cmd.exe")
            .args(["/d", "/c", "exit /b 19"])
            .spawn()
            .unwrap();
        let process = SessionProcess::new(SessionChild::Pipe(Box::new(child))).unwrap();
        let (sender, mut exit) = tokio::sync::watch::channel(None);
        let mut worker = process.observe(sender);
        let status = tokio::time::timeout(Duration::from_secs(5), exit.wait_for(Option::is_some))
            .await
            .unwrap()
            .unwrap()
            .clone()
            .unwrap()
            .unwrap();
        assert_eq!(status, SessionExit::Exited(19));
        worker.join().await.unwrap();
        process.stop().await.unwrap();
        process.close().await;
        assert_eq!(process.result(), Some(Ok(SessionExit::Exited(19))));
    }
}
