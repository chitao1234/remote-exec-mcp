use std::io;

use nix::libc;
use remote_exec_proto::rpc::ExecPtySize;
use tokio::signal::unix::{Signal, SignalKind, signal};

pub(super) async fn detach() -> io::Result<()> {
    signal(SignalKind::terminate())?.recv().await;
    Ok(())
}

pub(super) struct RawTerminal(Option<libc::termios>);

impl RawTerminal {
    pub(super) fn new(interactive: bool) -> io::Result<Self> {
        if !interactive {
            return Ok(Self(None));
        }
        let mut saved = std::mem::MaybeUninit::uninit();
        if unsafe { libc::tcgetattr(libc::STDIN_FILENO, saved.as_mut_ptr()) } < 0 {
            return Err(io::Error::last_os_error());
        }
        let saved = unsafe { saved.assume_init() };
        let mut raw = saved;
        unsafe { libc::cfmakeraw(&mut raw) };
        if unsafe { libc::tcsetattr(libc::STDIN_FILENO, libc::TCSANOW, &raw) } < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(Self(Some(saved)))
    }
}

impl Drop for RawTerminal {
    fn drop(&mut self) {
        if let Some(saved) = &self.0 {
            unsafe { libc::tcsetattr(libc::STDIN_FILENO, libc::TCSANOW, saved) };
        }
    }
}

pub(super) fn size() -> Option<ExecPtySize> {
    let mut size = std::mem::MaybeUninit::<libc::winsize>::uninit();
    if unsafe { libc::ioctl(libc::STDIN_FILENO, libc::TIOCGWINSZ, size.as_mut_ptr()) } < 0 {
        return None;
    }
    let size = unsafe { size.assume_init() };
    (size.ws_row != 0 && size.ws_col != 0).then_some(ExecPtySize {
        rows: size.ws_row,
        cols: size.ws_col,
    })
}

pub(super) struct Resize(Option<Signal>);

impl Resize {
    pub(super) fn new(interactive: bool) -> io::Result<Self> {
        Ok(Self(
            interactive
                .then(|| signal(SignalKind::window_change()))
                .transpose()?,
        ))
    }

    pub(super) async fn changed(&mut self) {
        match &mut self.0 {
            Some(signal) => {
                signal.recv().await;
            }
            None => std::future::pending().await,
        }
    }
}

pub(super) struct Interrupt(Signal);

impl Interrupt {
    pub(super) fn new() -> io::Result<Self> {
        signal(SignalKind::interrupt()).map(Self)
    }

    pub(super) async fn recv(&mut self) {
        self.0.recv().await;
    }
}
