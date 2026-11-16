mod client;
mod error;
mod identity;
mod link_slot;

pub use client::DaemonClient;
pub use error::DaemonClientError;
pub(crate) use identity::{DaemonIdentityDirectory, TargetIdentityBinding};
pub(crate) use link_slot::{ConnectionSnapshot, DaemonLinkSlot};
