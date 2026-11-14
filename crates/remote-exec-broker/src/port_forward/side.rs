use std::sync::Arc;

use crate::TargetHandle;

#[derive(Clone, Debug, PartialEq, Eq)]
pub(super) enum SideOwner {
    #[allow(dead_code, reason = "used by broker-host forward ownership tests")]
    BrokerHost,
    Target {
        name: String,
        daemon_instance_id: String,
    },
}

#[derive(Clone)]
pub enum SideHandle {
    Target {
        name: String,
        handle: TargetHandle,
        daemon_instance_id: String,
    },
}

impl SideHandle {
    pub fn target(name: String, handle: TargetHandle, daemon_instance_id: String) -> Self {
        Self::Target {
            name,
            handle,
            daemon_instance_id,
        }
    }

    pub fn name(&self) -> &str {
        match self {
            Self::Target { name, .. } => name,
        }
    }

    pub(super) fn owner(&self) -> SideOwner {
        match self {
            Self::Target {
                name,
                daemon_instance_id,
                ..
            } => SideOwner::Target {
                name: name.clone(),
                daemon_instance_id: daemon_instance_id.clone(),
            },
        }
    }

    pub(super) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        match self {
            Self::Target { handle, .. } => handle.daemon_link(),
        }
    }
}
