mod client;
mod error;
mod link_slot;

pub use client::DaemonClient;
pub use error::DaemonClientError;
pub(crate) use link_slot::{ConnectionSnapshot, DaemonLinkSlot};
