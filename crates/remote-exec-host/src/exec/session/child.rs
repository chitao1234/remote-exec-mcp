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

impl SessionChild {
    #[cfg(unix)]
    pub(super) fn process_id(&self) -> Option<u32> {
        match self {
            SessionChild::Pty(pty) => pty.child.process_id(),
            SessionChild::Pipe(child) => Some(child.id()),
        }
    }

    #[cfg(windows)]
    pub(super) fn with_process_handle<T>(
        &self,
        work: impl FnOnce(std::os::windows::io::BorrowedHandle<'_>) -> T,
    ) -> anyhow::Result<T> {
        use std::os::windows::io::{AsHandle, BorrowedHandle};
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

    #[cfg(windows)]
    pub(super) fn duplicate_process_handle(
        &self,
    ) -> anyhow::Result<std::os::windows::io::OwnedHandle> {
        use std::os::windows::io::{AsHandle, BorrowedHandle};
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
