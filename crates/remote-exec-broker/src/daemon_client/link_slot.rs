use std::sync::Arc;

use tokio::sync::watch;

use crate::daemon_link::DaemonLink;
use crate::target::CachedTargetHealthStatus;

#[derive(Clone, Default)]
pub(crate) struct ConnectionSnapshot {
    pub(crate) link: Option<Arc<DaemonLink>>,
    pub(crate) last_info: Option<remote_exec_proto::rpc::TargetInfoResponse>,
    pub(crate) health: Option<CachedTargetHealthStatus>,
}

/// The installed, verified connection and its liveness result. Updates from an
/// old connection must not change the state of its replacement.
#[derive(Clone)]
pub(crate) struct DaemonLinkSlot {
    state: Arc<watch::Sender<ConnectionSnapshot>>,
}

impl Default for DaemonLinkSlot {
    fn default() -> Self {
        let (state, _) = watch::channel(ConnectionSnapshot::default());
        Self {
            state: Arc::new(state),
        }
    }
}

impl DaemonLinkSlot {
    pub(crate) fn subscribe(&self) -> watch::Receiver<ConnectionSnapshot> {
        self.state.subscribe()
    }

    pub(crate) fn snapshot(&self) -> ConnectionSnapshot {
        let mut snapshot = self.state.borrow().clone();
        if snapshot.link.as_ref().is_some_and(|link| link.is_closed()) {
            snapshot.link = None;
            snapshot.health = Some(CachedTargetHealthStatus::Unhealthy);
        }
        snapshot
    }

    pub(crate) fn install(&self, link: Arc<DaemonLink>) {
        self.state.send_replace(ConnectionSnapshot {
            last_info: link.cached_info(),
            link: Some(link),
            health: Some(CachedTargetHealthStatus::Healthy),
        });
    }

    pub(crate) fn unavailable(&self) {
        let last_info = self.state.borrow().last_info.clone();
        self.state.send_replace(ConnectionSnapshot {
            last_info,
            link: None,
            health: Some(CachedTargetHealthStatus::Unhealthy),
        });
    }

    pub(crate) fn update(&self, link: &Arc<DaemonLink>, health: CachedTargetHealthStatus) {
        self.state.send_if_modified(|snapshot| {
            if !snapshot
                .link
                .as_ref()
                .is_some_and(|current| Arc::ptr_eq(current, link))
            {
                return false;
            }
            if snapshot.health == Some(health) {
                return false;
            }
            snapshot.health = Some(health);
            true
        });
    }

    pub(crate) fn clear(&self, link: &Arc<DaemonLink>) {
        // A retained forward can keep this Arc alive after the slot is empty.
        // Closing explicitly is what makes a reverse daemon reconnect.
        link.close();
        self.state.send_if_modified(|snapshot| {
            if !snapshot
                .link
                .as_ref()
                .is_some_and(|current| Arc::ptr_eq(current, link))
            {
                return false;
            }
            snapshot.link = None;
            snapshot.health = Some(CachedTargetHealthStatus::Unhealthy);
            true
        });
    }
}
