//! One owner for a root's native identity, exit observation and local resources.
//! Unix stop holds the same gate as waitpid until its last group signal, so a
//! reaped PID can never become the target of a later Drop/stop operation.

use futures_util::FutureExt;
use remote_exec_util::panic_message;
use std::panic::AssertUnwindSafe;

use std::sync::{Arc, Mutex as StdMutex};
#[cfg(unix)]
use std::time::Duration;

use tokio::sync::{Mutex, watch};

use super::child::SessionChild;
use super::output_pump::{CaptureWorker, ExitResult, SessionExit, spawn_capture_task};

pub(super) struct SessionProcess {
    child: StdMutex<Option<SessionChild>>,
    gate: Mutex<()>,
    exit: watch::Sender<Option<ExitResult>>,
    #[cfg(unix)]
    pid: nix::unistd::Pid,
    #[cfg(unix)]
    changes: StdMutex<Option<tokio::signal::unix::Signal>>,
    #[cfg(windows)]
    wait: StdMutex<Option<super::reader::native_wait::NativeWait>>,
    #[cfg(windows)]
    handle: StdMutex<Option<std::os::windows::io::OwnedHandle>>,
    #[cfg(windows)]
    stop_targets: StdMutex<Option<Vec<std::os::windows::io::OwnedHandle>>>,
}

fn wait_error(message: impl Into<String>) -> crate::HostRpcError {
    crate::HostRpcError::internal(remote_exec_proto::rpc::RpcErrorCode::Internal, message)
        .with_operation("exec_wait")
}

impl SessionProcess {
    pub(super) fn new(child: SessionChild) -> anyhow::Result<Arc<Self>> {
        let (exit, _) = watch::channel(None);
        #[cfg(unix)]
        let pid = nix::unistd::Pid::from_raw(
            child
                .process_id()
                .ok_or_else(|| anyhow::anyhow!("missing exec process identity"))?
                as i32,
        );
        #[cfg(unix)]
        let changes = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::child())?;
        #[cfg(windows)]
        let handle = child.duplicate_process_handle()?;
        #[cfg(windows)]
        let wait = super::reader::native_wait::NativeWait::new(handle.try_clone()?)?;
        Ok(Arc::new(Self {
            child: StdMutex::new(Some(child)),
            gate: Mutex::new(()),
            exit,
            #[cfg(unix)]
            pid,
            #[cfg(unix)]
            changes: StdMutex::new(Some(changes)),
            #[cfg(windows)]
            wait: StdMutex::new(Some(wait)),
            #[cfg(windows)]
            handle: StdMutex::new(Some(handle)),
            #[cfg(windows)]
            stop_targets: StdMutex::new(None),
        }))
    }

    pub(super) fn has_pending_stop(&self) -> bool {
        #[cfg(windows)]
        {
            self.stop_targets
                .lock()
                .unwrap_or_else(|p| p.into_inner())
                .is_some()
        }
        #[cfg(not(windows))]
        {
            false
        }
    }

    pub(super) fn subscribe(&self) -> watch::Receiver<Option<ExitResult>> {
        self.exit.subscribe()
    }

    pub(super) fn result(&self) -> Option<ExitResult> {
        self.exit.borrow().clone()
    }

    pub(super) fn observe(
        self: &Arc<Self>,
        output: watch::Sender<Option<ExitResult>>,
    ) -> CaptureWorker {
        let process = self.clone();
        spawn_capture_task(async move {
            let result = match AssertUnwindSafe(process.wait_native()).catch_unwind().await {
                Ok(result) => result,
                Err(panic) => Err(wait_error(format!(
                    "native exec wait panicked: {}",
                    panic_message(panic.as_ref())
                ))),
            };
            process.exit.send_replace(Some(result.clone()));
            output.send_replace(Some(result));
        })
    }

    #[cfg(unix)]
    async fn wait_native(&self) -> ExitResult {
        use nix::sys::wait::{WaitPidFlag, WaitStatus, waitpid};
        let mut changes = self
            .changes
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take()
            .expect("one native exit observer");
        loop {
            {
                let _gate = self.gate.lock().await;
                let result = match waitpid(self.pid, Some(WaitPidFlag::WNOHANG)) {
                    Ok(WaitStatus::Exited(_, code)) => Some(Ok(SessionExit::Exited(code))),
                    Ok(WaitStatus::Signaled(_, signal, _)) => {
                        Some(Ok(SessionExit::Signaled(signal as i32)))
                    }
                    Ok(WaitStatus::StillAlive) => None,
                    Err(nix::errno::Errno::EINTR) => continue,
                    Err(error) => Some(Err(wait_error(format!(
                        "waitpid for exec pid {} failed: {error}",
                        self.pid.as_raw()
                    )))),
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
                    self.pid.as_raw()
                )));
            }
        }
    }

    #[cfg(windows)]
    async fn wait_native(&self) -> ExitResult {
        use windows_sys::Win32::System::Threading::{GetExitCodeProcess, GetProcessId};
        let mut wait = self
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
            Err(wait_error(format!(
                "GetExitCodeProcess for exec pid {pid} failed: {cause}"
            )))
        } else {
            Ok(SessionExit::Exited(code as i32))
        }
    }

    #[cfg(not(any(unix, windows)))]
    async fn wait_native(&self) -> ExitResult {
        Err(wait_error("native process exit observation is unavailable"))
    }

    pub(super) async fn stop(self: &Arc<Self>) -> anyhow::Result<()> {
        let _gate = self.gate.lock().await;
        if self.result().is_some() {
            #[cfg(windows)]
            if self
                .stop_targets
                .lock()
                .unwrap_or_else(|p| p.into_inner())
                .is_some()
            {
                let process = self.clone();
                return tokio::task::spawn_blocking(move || process.stop_windows()).await?;
            }
            return Ok(());
        }
        #[cfg(unix)]
        {
            use nix::sys::signal::{Signal, killpg};
            match killpg(self.pid, Signal::SIGTERM) {
                Ok(()) => {
                    tokio::time::sleep(Duration::from_millis(50)).await;
                    if let Err(error) = killpg(self.pid, Signal::SIGKILL) {
                        if error != nix::errno::Errno::ESRCH {
                            return Err(anyhow::Error::new(error).context(format!(
                                "killpg(SIGKILL) for exec pid {}",
                                self.pid.as_raw()
                            )));
                        }
                    }
                }
                Err(nix::errno::Errno::ESRCH) => {}
                Err(error) => {
                    return Err(anyhow::Error::new(error).context(format!(
                        "killpg(SIGTERM) for exec pid {}",
                        self.pid.as_raw()
                    )));
                }
            }
        }
        #[cfg(windows)]
        {
            let process = self.clone();
            tokio::task::spawn_blocking(move || process.stop_windows()).await??;
        }
        drop(_gate);
        let mut exit = self.subscribe();
        while exit.borrow().is_none() {
            exit.changed().await?;
        }
        Ok(())
    }

    pub(super) fn resize(&self, size: remote_exec_proto::rpc::ExecPtySize) -> anyhow::Result<()> {
        let mut child = self.child.lock().unwrap_or_else(|p| p.into_inner());
        child
            .as_mut()
            .ok_or_else(|| anyhow::anyhow!("exec resources are closed"))?
            .resize_pty(size)
    }

    pub(super) async fn finish_output(self: &Arc<Self>) -> anyhow::Result<bool> {
        #[cfg(all(windows, feature = "winpty"))]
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

    pub(super) async fn close(self: &Arc<Self>) {
        let child = self.child.lock().unwrap_or_else(|p| p.into_inner()).take();
        #[cfg(windows)]
        self.handle.lock().unwrap_or_else(|p| p.into_inner()).take();
        #[cfg(windows)]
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
        #[cfg(not(windows))]
        drop(child);
    }
}

#[cfg(windows)]
impl SessionProcess {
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

/// Until a spawned root is installed in SessionProcess, the launch path owns
/// failure cleanup. It never waits for output EOF or hands out an unowned PID.
pub(super) struct LaunchGuard {
    #[cfg(unix)]
    pid: Option<nix::unistd::Pid>,
    #[cfg(windows)]
    handle: Option<std::os::windows::io::OwnedHandle>,
}
impl LaunchGuard {
    pub(super) fn new(child: &SessionChild) -> anyhow::Result<Self> {
        #[cfg(windows)]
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
            #[cfg(unix)]
            pid: child
                .process_id()
                .map(|pid| nix::unistd::Pid::from_raw(pid as i32)),
            #[cfg(windows)]
            handle: Some(handle),
        })
    }
    pub(super) fn installed(&mut self) {
        #[cfg(unix)]
        {
            self.pid.take();
        }
        #[cfg(windows)]
        {
            self.handle.take();
        }
    }
}
impl Drop for LaunchGuard {
    fn drop(&mut self) {
        #[cfg(unix)]
        if let Some(pid) = self.pid.take() {
            if let Err(error) = nix::sys::signal::killpg(pid, nix::sys::signal::Signal::SIGKILL) {
                if error != nix::errno::Errno::ESRCH {
                    tracing::warn!(%error, pid = pid.as_raw(), "failed launch killpg(SIGKILL) failed");
                }
            }
            if let Err(error) = nix::sys::wait::waitpid(pid, None) {
                tracing::warn!(%error, pid = pid.as_raw(), "failed launch waitpid failed");
            }
        }
        #[cfg(windows)]
        if let Some(handle) = self.handle.take() {
            use std::os::windows::io::AsHandle;
            stop_failed_windows_launch(handle.as_handle());
        }
    }
}

#[cfg(windows)]
fn stop_failed_windows_launch(handle: std::os::windows::io::BorrowedHandle<'_>) {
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

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use std::process::Command;

    #[tokio::test]
    async fn fast_root_exit_is_recorded_once_without_reaping_unrelated_children() {
        let root = Command::new("/bin/sh")
            .args(["-c", "exit 7"])
            .spawn()
            .unwrap();
        let mut unrelated = Command::new("/bin/sh")
            .args(["-c", "exit 9"])
            .spawn()
            .unwrap();
        let process = SessionProcess::new(SessionChild::Pipe(Box::new(root))).unwrap();
        let (exit, mut observed) = watch::channel(None);
        let mut waiter = process.observe(exit);
        tokio::time::timeout(Duration::from_secs(2), async {
            while observed.borrow().is_none() {
                observed.changed().await.unwrap();
            }
        })
        .await
        .unwrap();
        waiter.join().await.unwrap();
        assert_eq!(process.result(), Some(Ok(SessionExit::Exited(7))));
        process.stop().await.unwrap();
        assert_eq!(process.result(), Some(Ok(SessionExit::Exited(7))));
        assert_eq!(unrelated.wait().unwrap().code(), Some(9));
        process.close().await;
    }

    #[tokio::test]
    async fn wait_error_reaches_source_terminal_without_becoming_write_failure() {
        let mut root = Command::new("/bin/sh")
            .args(["-c", "exit 7"])
            .spawn()
            .unwrap();
        root.wait().unwrap();
        let process = SessionProcess::new(SessionChild::Pipe(Box::new(root))).unwrap();
        let (sender, receiver) = tokio::sync::mpsc::channel(1);
        let output = super::super::output_pump::start_output_pump(
            receiver,
            super::super::output_pump::SessionWriter::Closed,
            None,
            None,
            super::super::spawn::test_replay_log(),
            Some(process),
        );
        drop(sender);
        tokio::time::timeout(Duration::from_secs(2), output.join_capture())
            .await
            .unwrap();
        let failure = output.capture_error().unwrap();
        assert_eq!(failure.code.as_str(), "internal_error");
        assert_eq!(failure.operation.as_deref(), Some("exec_wait"));
        assert!(failure.message.contains("waitpid"));
    }

    #[tokio::test]
    async fn lost_wait_rights_do_not_invent_a_successful_exit() {
        let mut root = Command::new("/bin/sh")
            .args(["-c", "exit 7"])
            .spawn()
            .unwrap();
        assert_eq!(root.wait().unwrap().code(), Some(7));
        let process = SessionProcess::new(SessionChild::Pipe(Box::new(root))).unwrap();
        let (exit, _) = watch::channel(None);
        let mut waiter = process.observe(exit);
        tokio::time::timeout(Duration::from_secs(2), waiter.join())
            .await
            .unwrap()
            .unwrap();
        let failure = process.result().unwrap().unwrap_err();
        assert_eq!(failure.operation.as_deref(), Some("exec_wait"));
        assert_eq!(failure.code.as_str(), "internal_error");
        assert!(failure.message.contains("waitpid"));
        assert!(failure.message.contains("ECHILD") || failure.message.contains("No child"));
        process.stop().await.unwrap(); // Reaping failure revokes signal rights too.
        process.close().await;
    }
}
