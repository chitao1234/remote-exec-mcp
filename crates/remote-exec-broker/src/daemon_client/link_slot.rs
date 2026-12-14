use std::sync::Arc;

use tokio::sync::watch;

use crate::daemon_link::DaemonLink;
use crate::target::CachedTargetHealthStatus;

#[derive(Clone, Default)]
pub(crate) struct ConnectionSnapshot {
    pub(crate) link: Option<Arc<DaemonLink>>,
    pub(crate) last_info: Option<Arc<remote_exec_proto::rpc::TargetInfoResponse>>,
    pub(crate) health: Option<CachedTargetHealthStatus>,
    pub(crate) disconnected_at: Option<tokio::time::Instant>,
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

    pub(crate) fn current_link(&self) -> Option<Arc<DaemonLink>> {
        self.state
            .borrow()
            .link
            .as_ref()
            .filter(|link| !link.is_closed())
            .cloned()
    }

    pub(crate) fn install(&self, link: Arc<DaemonLink>) {
        let previous = self.state.send_replace(ConnectionSnapshot {
            last_info: Some(link.cached_info()),
            link: Some(link.clone()),
            health: Some(CachedTargetHealthStatus::Healthy),
            disconnected_at: None,
        });
        if let Some(previous) = previous.link {
            if !Arc::ptr_eq(&previous, &link) {
                previous.close();
            }
        }
    }

    pub(crate) fn unavailable(&self) {
        self.close_current();
    }

    pub(crate) fn close_current(&self) -> Option<Arc<DaemonLink>> {
        let mut previous = None;
        self.state.send_modify(|snapshot| {
            previous = snapshot.link.take();
            if previous.is_some() {
                snapshot.disconnected_at = Some(tokio::time::Instant::now());
            }
            snapshot.health = Some(CachedTargetHealthStatus::Unhealthy);
        });
        if let Some(previous) = &previous {
            previous.close();
        }
        previous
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
            snapshot.disconnected_at = Some(tokio::time::Instant::now());
            snapshot.health = Some(CachedTargetHealthStatus::Unhealthy);
            true
        });
    }
}
