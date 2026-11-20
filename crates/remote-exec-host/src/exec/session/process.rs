//! One owner for a root's native identity, exit observation and local resources.
//! Unix stop holds the same gate as waitpid until its last group signal, so a
//! reaped PID can never become the target of a later Drop/stop operation.

use std::sync::{Arc, Mutex as StdMutex};
#[cfg(unix)]
use std::time::Duration;

use tokio::sync::{Mutex, watch};

use super::child::SessionChild;
use super::output_pump::{CaptureWorker, SessionExit, spawn_capture_task};

pub(super) struct SessionProcess {
    child: StdMutex<Option<SessionChild>>,
    gate: Mutex<()>,
    exit: watch::Sender<Option<SessionExit>>,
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

    pub(super) fn subscribe(&self) -> watch::Receiver<Option<SessionExit>> {
        self.exit.subscribe()
    }

    pub(super) fn result(&self) -> Option<SessionExit> {
        *self.exit.borrow()
    }

    pub(super) fn observe(
        self: &Arc<Self>,
        output: watch::Sender<Option<SessionExit>>,
    ) -> CaptureWorker {
        let process = self.clone();
        spawn_capture_task(async move {
            let result = process.wait_native().await;
            process.exit.send_replace(Some(result));
            output.send_replace(Some(result));
        })
    }

    #[cfg(unix)]
    async fn wait_native(&self) -> SessionExit {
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
                    Ok(WaitStatus::Exited(_, code)) => Some(SessionExit::Exited(code)),
                    Ok(WaitStatus::Signaled(_, signal, _)) => {
                        Some(SessionExit::Signaled(signal as i32))
                    }
                    Ok(WaitStatus::StillAlive) => None,
                    Err(nix::errno::Errno::EINTR) => continue,
                    Err(error) => {
                        tracing::error!(%error, pid = self.pid.as_raw(), "collecting exec exit status failed");
                        Some(SessionExit::Unknown)
                    }
                    Ok(_) => None,
                };
                if let Some(result) = result {
                    // Publication and removal of signal rights share the gate.
                    self.exit.send_replace(Some(result));
                    return result;
                }
            }
            if changes.recv().await.is_none() {
                return SessionExit::Unknown;
            }
        }
    }

    #[cfg(windows)]
    async fn wait_native(&self) -> SessionExit {
        use windows_sys::Win32::System::Threading::GetExitCodeProcess;
        let mut wait = self
            .wait
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take()
            .expect("one native exit observer");
        (&mut wait).await;
        let mut code = 0;
        if unsafe { GetExitCodeProcess(wait.raw_handle(), &mut code) } == 0 {
            tracing::error!(error = %std::io::Error::last_os_error(), "reading exec exit status failed");
            SessionExit::Unknown
        } else {
            SessionExit::Exited(code as i32)
        }
    }

    #[cfg(not(any(unix, windows)))]
    async fn wait_native(&self) -> SessionExit {
        SessionExit::Unknown
    }

    pub(super) async fn interrupt(
        self: &Arc<Self>,
        stop: &tokio_util::sync::CancellationToken,
    ) -> anyhow::Result<()> {
        #[cfg(unix)]
        {
            use nix::sys::signal::{Signal, killpg};
            let signalled = {
                let _gate = self.gate.lock().await;
                if self.result().is_some() {
                    return Ok(());
                }
                if stop.is_cancelled() {
                    false
                } else {
                    match killpg(self.pid, Signal::SIGINT) {
                        Ok(()) => true,
                        Err(nix::errno::Errno::ESRCH) => false,
                        Err(error) => {
                            tracing::warn!(%error, pid = self.pid.as_raw(), "sending SIGINT failed");
                            false
                        }
                    }
                }
            };
            if signalled {
                let mut exit = self.subscribe();
                // The reaper may collect a cooperative exit during this wait.
                tokio::select! {
                    result = exit.wait_for(|result| result.is_some()) => {
                        result?;
                        return Ok(());
                    }
                    _ = stop.cancelled() => {}
                    _ = tokio::time::sleep(Duration::from_millis(250)) => {}
                }
            }
        }
        #[cfg(not(unix))]
        let _ = stop;
        self.stop().await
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
                            return Err(error.into());
                        }
                    }
                }
                Err(nix::errno::Errno::ESRCH) => {}
                Err(error) => return Err(error.into()),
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
                tracing::error!(%error, "closing exec native resources failed");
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
                    failure = Some(error);
                }
            }
        }
        if let Some(error) = failure {
            *self.stop_targets.lock().unwrap_or_else(|p| p.into_inner()) = Some(targets);
            return Err(error.into());
        }
        for handle in &targets {
            if unsafe { WaitForSingleObject(handle.as_raw_handle(), INFINITE) } != WAIT_OBJECT_0 {
                let error = std::io::Error::last_os_error();
                *self.stop_targets.lock().unwrap_or_else(|p| p.into_inner()) = Some(targets);
                return Err(error.into());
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
                let _ = child.with_process_handle(|handle| {
                    use std::os::windows::io::AsRawHandle;
                    use windows_sys::Win32::Foundation::WAIT_OBJECT_0;
                    use windows_sys::Win32::System::Threading::{
                        INFINITE, TerminateProcess, WaitForSingleObject,
                    };
                    if unsafe { WaitForSingleObject(handle.as_raw_handle(), 0) } != WAIT_OBJECT_0 {
                        unsafe {
                            TerminateProcess(handle.as_raw_handle(), 1);
                            WaitForSingleObject(handle.as_raw_handle(), INFINITE);
                        }
                    }
                });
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
            let _ = nix::sys::signal::killpg(pid, nix::sys::signal::Signal::SIGKILL);
            let _ = nix::sys::wait::waitpid(pid, None);
        }
        #[cfg(windows)]
        if let Some(handle) = self.handle.take() {
            use std::os::windows::io::AsRawHandle;
            use windows_sys::Win32::Foundation::WAIT_OBJECT_0;
            use windows_sys::Win32::System::Threading::{
                INFINITE, TerminateProcess, WaitForSingleObject,
            };
            if unsafe { WaitForSingleObject(handle.as_raw_handle(), 0) } != WAIT_OBJECT_0 {
                unsafe {
                    TerminateProcess(handle.as_raw_handle(), 1);
                    WaitForSingleObject(handle.as_raw_handle(), INFINITE);
                }
            }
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
        waiter.join().await;
        assert_eq!(process.result(), Some(SessionExit::Exited(7)));
        process.stop().await.unwrap();
        assert_eq!(process.result(), Some(SessionExit::Exited(7)));
        assert_eq!(unrelated.wait().unwrap().code(), Some(9));
        process.close().await;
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
            .unwrap();
        assert_eq!(process.result(), Some(SessionExit::Unknown));
        process.stop().await.unwrap(); // Reaping failure revokes signal rights too.
        process.close().await;
    }
}
