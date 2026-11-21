//! Native cancellation belongs to the source session, independently of process
//! exit and output EOF. Abandon wakes a physical read and cleanup still joins it.

#[cfg(unix)]
mod unix;
#[cfg(unix)]
pub(crate) use unix::OutputReader;
#[cfg(unix)]
pub(super) use unix::{PollWake, wait_writable};

#[cfg(windows)]
pub(super) mod native_wait;
#[cfg(windows)]
mod windows;
#[cfg(windows)]
pub(crate) use windows::{InputWriter, OutputReader, ReaderWake, input_pipe, output_pipe};
