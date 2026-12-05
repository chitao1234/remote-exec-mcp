mod cleanup;
mod limits;
mod side;
mod store;
mod supervisor;

use std::time::Duration;

pub use limits::BrokerPortForwardLimits;
pub use side::SideHandle;
pub(crate) use store::{ForwardRecordPermit, OpenBatchInterest};
pub use store::{ForwardResultHandoff, PortForwardFilter, PortForwardStore, close_all};
pub(crate) use supervisor::normalize_spec;
pub use supervisor::open_forward;

// One deadline covers relay shutdown, cleanup admission and remote removal.
const FORWARD_CLOSE_TIMEOUT: Duration = Duration::from_secs(30);
pub(crate) use cleanup::{CleanupWork, ForwardCleanupHandle};
