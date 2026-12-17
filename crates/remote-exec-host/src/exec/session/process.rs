//! One owner for a root's native identity, exit observation and local resources.
//! Unix stop holds the same gate as waitpid until its last group signal, so a
//! reaped PID can never become the target of a later Drop/stop operation.

use futures_util::FutureExt;
use remote_exec_proto::generated::contract::ExecFailurePhase;
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_util::panic_message;
use std::panic::AssertUnwindSafe;

use std::sync::{Arc, Mutex as StdMutex};

use tokio::sync::{Mutex, watch};

use super::child::SessionChild;
use super::output_pump::{CaptureWorker, ExitResult, spawn_capture_task};

#[cfg(unix)]
#[path = "process/unix.rs"]
mod native;
#[cfg(windows)]
#[path = "process/windows.rs"]
mod native;
#[cfg(not(any(unix, windows)))]
#[path = "process/unsupported.rs"]
mod native;

pub(super) use native::LaunchGuard;

pub(super) struct SessionProcess {
    child: StdMutex<Option<SessionChild>>,
    gate: Mutex<()>,
    exit: watch::Sender<Option<ExitResult>>,
    native: native::ProcessState,
}

fn wait_error(message: impl Into<String>) -> crate::HostRpcError {
    crate::HostRpcError::internal(remote_exec_proto::rpc::RpcErrorCode::Internal, message)
        .with_operation("exec_wait")
        .with_extension(
            "phase",
            ExtensionValue::string(ExecFailurePhase::ProcessWait.wire_value()),
        )
}

fn wait_io_error(message: impl Into<String>, error: std::io::Error) -> crate::HostRpcError {
    remote_exec_proto::system_error::with_io(
        crate::HostRpcError::internal(remote_exec_proto::rpc::RpcErrorCode::Internal, message)
            .with_operation("exec_wait")
            .with_extension(
                "phase",
                ExtensionValue::string(ExecFailurePhase::ProcessWait.wire_value()),
            ),
        None,
        &error,
    )
}

impl SessionProcess {
    pub(super) fn new(child: SessionChild) -> anyhow::Result<Arc<Self>> {
        let (exit, _) = watch::channel(None);
        let native = native::ProcessState::new(&child)?;
        Ok(Arc::new(Self {
            child: StdMutex::new(Some(child)),
            gate: Mutex::new(()),
            exit,
            native,
        }))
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
            process.exit.send_if_modified(|exit| {
                if exit.is_some() {
                    return false;
                }
                *exit = Some(result.clone());
                true
            });
            output.send_replace(Some(result));
        })
    }

    pub(super) async fn interrupt(
        self: &Arc<Self>,
        stop: &tokio_util::sync::CancellationToken,
    ) -> anyhow::Result<()> {
        #[cfg(unix)]
        {
            let signalled = {
                let _gate = self.gate.lock().await;
                if self.result().is_some() {
                    return Ok(());
                }
                !stop.is_cancelled() && self.interrupt_native()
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
                    _ = tokio::time::sleep(std::time::Duration::from_millis(250)) => {}
                }
            }
        }
        #[cfg(not(unix))]
        let _ = stop;
        self.stop().await
    }

    pub(super) async fn stop(self: &Arc<Self>) -> anyhow::Result<()> {
        let gate = self.gate.lock().await;
        if self.result().is_some() {
            if self.has_pending_stop() {
                return self.stop_native().await;
            }
            return Ok(());
        }
        self.stop_native().await?;
        drop(gate);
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

    #[cfg(not(windows))]
    pub(super) async fn finish_output(self: &Arc<Self>) -> anyhow::Result<bool> {
        Ok(false)
    }

    #[cfg(not(windows))]
    pub(super) async fn close(self: &Arc<Self>) {
        let child = self.child.lock().unwrap_or_else(|p| p.into_inner()).take();
        drop(child);
    }
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use crate::exec::session::output_pump::SessionExit;
    use std::process::Command;
    use std::time::Duration;

    #[cfg(target_os = "macos")]
    #[tokio::test]
    async fn stopping_an_exited_group_preserves_the_wait_status() {
        use nix::libc;
        use std::os::unix::process::CommandExt;

        let root = Command::new("/bin/sh")
            .args(["-c", "exit 17"])
            .process_group(0)
            .spawn()
            .unwrap();
        let pid = root.id();
        let process = SessionProcess::new(SessionChild::Pipe(Box::new(root))).unwrap();
        tokio::task::spawn_blocking(move || {
            let mut info = std::mem::MaybeUninit::<libc::siginfo_t>::uninit();
            // Leave the root waitable so stop must signal before the observer reaps it.
            loop {
                let result = unsafe {
                    libc::waitid(
                        libc::P_PID,
                        pid,
                        info.as_mut_ptr(),
                        libc::WEXITED | libc::WNOWAIT,
                    )
                };
                if result == 0 {
                    break;
                }
                assert_eq!(
                    std::io::Error::last_os_error().raw_os_error(),
                    Some(libc::EINTR)
                );
            }
        })
        .await
        .unwrap();

        process.stop().await.unwrap();
        let (exit, mut observed) = watch::channel(None);
        let mut waiter = process.observe(exit);
        tokio::time::timeout(Duration::from_secs(2), waiter.join())
            .await
            .unwrap()
            .unwrap();
        assert_eq!(
            observed.borrow_and_update().as_ref(),
            Some(&Ok(SessionExit::Exited(17)))
        );
    }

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
            None,
        );
        drop(sender);
        tokio::time::timeout(Duration::from_secs(2), output.join_capture())
            .await
            .unwrap();
        let failure = output.capture_error().unwrap();
        assert_eq!(failure.code.as_str(), "internal_error");
        assert_eq!(failure.operation.as_deref(), Some("exec_wait"));
        assert!(!failure.message.is_empty());
        assert_eq!(
            failure.system.as_ref().and_then(|system| system.os_code),
            Some(nix::libc::ECHILD)
        );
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
        assert_eq!(
            failure
                .details
                .get("phase")
                .and_then(|value| value.as_str()),
            Some("process_wait")
        );
        assert_eq!(
            failure.system.as_ref().and_then(|system| system.os_code),
            Some(nix::libc::ECHILD)
        );
        process.stop().await.unwrap(); // Reaping failure revokes signal rights too.
        process.close().await;
    }
}
