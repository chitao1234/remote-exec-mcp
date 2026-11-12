mod client;
mod error;

pub use client::DaemonClient;
pub(crate) use client::DaemonLinkSlot;
pub use error::DaemonClientError;
