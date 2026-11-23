//! Normal finish drains a finite native tail; abandonment may discard it. The
//! physical reader owns the cutoff and any pending I/O until it is collected.

use std::sync::atomic::{AtomicU8, Ordering};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub(crate) enum ReadInterest {
    Capture,
    Finish,
    Abandon,
}

pub(super) struct ReadControl(AtomicU8);

impl ReadControl {
    pub(super) fn new() -> Self {
        Self(AtomicU8::new(ReadInterest::Capture as u8))
    }

    pub(super) fn interest(&self) -> ReadInterest {
        match self.0.load(Ordering::Acquire) {
            0 => ReadInterest::Capture,
            1 => ReadInterest::Finish,
            _ => ReadInterest::Abandon,
        }
    }

    pub(super) fn finish(&self) {
        let _ = self.0.compare_exchange(
            ReadInterest::Capture as u8,
            ReadInterest::Finish as u8,
            Ordering::AcqRel,
            Ordering::Acquire,
        );
    }

    pub(super) fn abandon(&self) {
        self.0.store(ReadInterest::Abandon as u8, Ordering::Release);
    }
}

#[cfg(unix)]
mod unix;
#[cfg(unix)]
pub(super) use unix::wait_writable;
#[cfg(unix)]
pub(crate) use unix::{OutputReader, ReaderWake};

#[cfg(windows)]
pub(super) mod native_wait;
#[cfg(windows)]
mod windows;
#[cfg(windows)]
pub(crate) use windows::{InputWriter, OutputReader, ReaderWake, input_pipe, output_pipe};
