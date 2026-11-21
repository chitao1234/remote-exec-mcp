//! Native cancellation belongs to the source session, independently of process
//! exit and output EOF. Abandon wakes a physical read and cleanup still joins it.

#[cfg(unix)]
mod unix;
#[cfg(unix)]
pub(crate) use unix::OutputReader;
#[cfg(unix)]
pub(super) use unix::wait_writable;

#[cfg(windows)]
pub(super) mod native_wait;
#[cfg(windows)]
mod windows;
#[cfg(all(windows, feature = "winpty"))]
pub(crate) use windows::ReaderWake;
#[cfg(windows)]
pub(crate) use windows::{InputWriter, OutputReader, input_pipe, output_pipe};
