//! Capture readers keep ownership of native I/O until it is collected.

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
