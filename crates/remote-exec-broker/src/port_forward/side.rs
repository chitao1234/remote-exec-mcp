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

    pub(super) async fn instance_changed(&self) -> bool {
        match self {
            Self::Target {
                handle,
                daemon_instance_id,
                ..
            } => handle
                .cached_daemon_info()
                .await
                .is_some_and(|info| info.daemon_instance_id != *daemon_instance_id),
        }
    }

    pub(super) async fn cleanup_link(
        &self,
    ) -> Result<Option<Arc<crate::daemon_link::DaemonLink>>, ()> {
        match self {
            Self::Target {
                handle,
                daemon_instance_id,
                ..
            } => {
                let link = handle.daemon_link();
                let current_instance = match &link {
                    Some(link) => link.cached_info().map(|info| info.daemon_instance_id),
                    None => handle
                        .cached_daemon_info()
                        .await
                        .map(|info| info.daemon_instance_id),
                };
                if current_instance.is_some_and(|current| current != *daemon_instance_id) {
                    return Err(());
                }
                Ok(link)
            }
        }
    }

    pub(super) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        match self {
            Self::Target { handle, .. } => handle.daemon_link(),
        }
    }
}
