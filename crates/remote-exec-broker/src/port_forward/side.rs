use std::sync::Arc;

use crate::TargetHandle;
use remote_exec_proto::port_forward::ForwardId;

use super::{CleanupWork, ForwardCleanupHandle, ForwardRecordPermit};

#[derive(Clone)]
pub(super) struct SideOwner {
    pub(super) name: String,
    pub(super) daemon_instance_id: String,
}

impl SideOwner {
    pub(super) fn matches(&self, name: &str, instance: &str) -> bool {
        self.name == name && self.daemon_instance_id == instance
    }
}

#[derive(Clone)]
pub struct SideHandle {
    name: String,
    handle: TargetHandle,
    daemon_instance_id: String,
    daemon_id: String,
}

pub(super) enum SideWatch {
    Remote(tokio::sync::watch::Receiver<crate::daemon_client::ConnectionSnapshot>),
    Local(tokio::sync::watch::Receiver<remote_exec_mux::MuxState>),
}

impl SideWatch {
    pub(super) async fn changed(&mut self) -> anyhow::Result<()> {
        match self {
            Self::Remote(receiver) => receiver.changed().await?,
            Self::Local(receiver) => receiver.changed().await?,
        }
        Ok(())
    }
}

impl SideHandle {
    pub(super) fn same_owner(&self, other: &Self) -> bool {
        self.name == other.name
            && self.daemon_id == other.daemon_id
            && self.daemon_instance_id == other.daemon_instance_id
    }

    pub(super) fn cleanup_handle(&self) -> ForwardCleanupHandle {
        self.handle.backend().forward_cleanup_handle()
    }

    pub(super) fn cleanup_work(
        &self,
        forward_id: ForwardId,
        record: Arc<ForwardRecordPermit>,
        deadline: tokio::time::Instant,
    ) -> CleanupWork {
        CleanupWork {
            daemon_id: self.daemon_id.clone(),
            daemon_instance_id: self.daemon_instance_id.clone(),
            forward_id,
            record,
            deadline,
        }
    }

    pub fn target(
        name: String,
        handle: TargetHandle,
        daemon_id: String,
        daemon_instance_id: String,
    ) -> Self {
        Self {
            name,
            handle,
            daemon_instance_id,
            daemon_id,
        }
    }

    pub fn name(&self) -> &str {
        &self.name
    }

    pub(super) fn setup_timeout(&self) -> std::time::Duration {
        self.handle
            .backend()
            .remote_client()
            .map_or(std::time::Duration::from_secs(10), |client| {
                client
                    .request_timeout()
                    .min(std::time::Duration::from_secs(10))
            })
    }

    pub(super) fn owner(&self) -> SideOwner {
        SideOwner {
            name: self.name.clone(),
            daemon_instance_id: self.daemon_instance_id.clone(),
        }
    }

    pub(super) fn watch(&self) -> SideWatch {
        if let Some(client) = self.handle.backend().remote_client() {
            SideWatch::Remote(client.subscribe_connection())
        } else {
            SideWatch::Local(
                self.handle
                    .daemon_link()
                    .expect("local forward target has a mux link")
                    .state(),
            )
        }
    }

    pub(super) async fn instance_changed(&self) -> bool {
        self.handle.cached_daemon_info().await.is_some_and(|info| {
            info.daemon_instance_id != self.daemon_instance_id || info.daemon_id != self.daemon_id
        })
    }

    pub(super) fn validate_link(
        &self,
        link: &crate::daemon_link::DaemonLink,
    ) -> anyhow::Result<()> {
        let info = link.cached_info();
        let matches =
            info.daemon_id == self.daemon_id && info.daemon_instance_id == self.daemon_instance_id;
        if matches {
            return Ok(());
        }
        Err(remote_exec_proto::error::Error::new(
            remote_exec_proto::rpc::RpcErrorCode::ForwardUnavailable,
            "forward link does not belong to its original daemon instance",
        )
        .with_target(&self.name)
        .with_instance_id(&self.daemon_instance_id)
        .into())
    }

    pub(super) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.handle.daemon_link()
    }
}
