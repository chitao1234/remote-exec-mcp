//! Process signals. Keep the registration outside the resources it protects.
//!
//! Windows close/logoff/shutdown callbacks must remain alive until cleanup ends;
//! an async notification alone does not postpone the OS's process termination.

#[cfg(unix)]
mod platform {
    use std::io;
    use tokio::signal::unix::{Signal, SignalKind, signal};

    pub struct ShutdownSignal {
        interrupt: Signal,
        terminate: Signal,
    }

    impl ShutdownSignal {
        pub fn new() -> io::Result<Self> {
            Ok(Self {
                interrupt: signal(SignalKind::interrupt())?,
                terminate: signal(SignalKind::terminate())?,
            })
        }

        pub async fn wait(&mut self) {
            tokio::select! {
                _ = self.interrupt.recv() => {},
                _ = self.terminate.recv() => {},
            }
        }
    }
}

#[cfg(windows)]
mod platform {
    use std::io;
    use std::sync::{Condvar, Mutex, OnceLock};
    use tokio::sync::Notify;
    use windows_sys::Win32::System::Console::{
        CTRL_BREAK_EVENT, CTRL_C_EVENT, CTRL_CLOSE_EVENT, CTRL_LOGOFF_EVENT, CTRL_SHUTDOWN_EVENT,
        SetConsoleCtrlHandler,
    };

    struct ConsoleShutdown {
        requested: Notify,
        completed: Mutex<bool>,
        completion: Condvar,
    }

    impl ConsoleShutdown {
        fn new() -> Self {
            Self {
                requested: Notify::new(),
                completed: Mutex::new(false),
                completion: Condvar::new(),
            }
        }

        fn handle(&self, event: u32) -> bool {
            match event {
                CTRL_C_EVENT | CTRL_BREAK_EVENT => self.requested.notify_one(),
                CTRL_CLOSE_EVENT | CTRL_LOGOFF_EVENT | CTRL_SHUTDOWN_EVENT => {
                    self.requested.notify_one();
                    let mut completed = self.completed.lock().unwrap_or_else(|p| p.into_inner());
                    while !*completed {
                        completed = self
                            .completion
                            .wait(completed)
                            .unwrap_or_else(|p| p.into_inner());
                    }
                }
                _ => return false,
            }
            true
        }

        fn complete(&self) {
            *self.completed.lock().unwrap_or_else(|p| p.into_inner()) = true;
            self.completion.notify_all();
        }
    }

    // Windows can have a callback in flight after unregistration. This state
    // lives for the process, so those callbacks never access a destroyed guard.
    static CONSOLE: OnceLock<ConsoleShutdown> = OnceLock::new();

    unsafe extern "system" fn handler(event: u32) -> i32 {
        i32::from(CONSOLE.get().is_some_and(|state| state.handle(event)))
    }

    pub struct ShutdownSignal;

    impl ShutdownSignal {
        /// Install once at the process entrypoint; drop only after runtime cleanup.
        pub fn new() -> io::Result<Self> {
            CONSOLE.set(ConsoleShutdown::new()).map_err(|_| {
                io::Error::new(
                    io::ErrorKind::AlreadyExists,
                    "shutdown handler already installed",
                )
            })?;
            if unsafe { SetConsoleCtrlHandler(Some(handler), 1) } == 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(Self)
        }

        pub async fn wait(&mut self) {
            // notify_one retains a permit when the signal arrives during startup.
            CONSOLE
                .get()
                .expect("installed console handler")
                .requested
                .notified()
                .await;
        }
    }

    impl Drop for ShutdownSignal {
        fn drop(&mut self) {
            CONSOLE.get().expect("installed console handler").complete();
            unsafe { SetConsoleCtrlHandler(Some(handler), 0) };
        }
    }

    #[cfg(test)]
    mod tests {
        use super::*;
        use std::sync::{Arc, mpsc};
        use std::time::Duration;

        #[tokio::test]
        async fn every_console_event_requests_shutdown_and_closing_events_wait_for_cleanup() {
            for event in [
                CTRL_C_EVENT,
                CTRL_BREAK_EVENT,
                CTRL_CLOSE_EVENT,
                CTRL_LOGOFF_EVENT,
                CTRL_SHUTDOWN_EVENT,
            ] {
                let state = Arc::new(ConsoleShutdown::new());
                let callback = state.clone();
                let (finished, observed) = mpsc::channel();
                let thread = std::thread::spawn(move || {
                    finished.send(callback.handle(event)).unwrap();
                });
                tokio::time::timeout(Duration::from_secs(2), state.requested.notified())
                    .await
                    .unwrap();
                if matches!(
                    event,
                    CTRL_CLOSE_EVENT | CTRL_LOGOFF_EVENT | CTRL_SHUTDOWN_EVENT
                ) {
                    assert!(matches!(
                        observed.try_recv(),
                        Err(mpsc::TryRecvError::Empty)
                    ));
                    state.complete();
                }
                assert!(observed.recv_timeout(Duration::from_secs(2)).unwrap());
                thread.join().unwrap();
                // A callback already dispatched when registration ends is safe.
                state.complete();
                assert!(state.handle(event));
            }
            assert!(!ConsoleShutdown::new().handle(u32::MAX));
        }
    }
}

#[cfg(not(any(unix, windows)))]
mod platform {
    pub struct ShutdownSignal;
    impl ShutdownSignal {
        pub fn new() -> std::io::Result<Self> {
            Ok(Self)
        }
        pub async fn wait(&mut self) {
            std::future::pending::<()>().await;
        }
    }
}

pub use platform::ShutdownSignal;
