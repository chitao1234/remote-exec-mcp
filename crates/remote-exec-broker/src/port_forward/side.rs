use std::sync::Arc;

use crate::TargetHandle;
use crate::daemon_client::DaemonInstance;
use crate::target::InstanceConnection;
use remote_exec_proto::port_forward::ForwardId;

use super::{CleanupWork, ForwardCleanupHandle, ForwardRecordPermit};

#[derive(Clone)]
pub struct SideHandle {
    name: String,
    handle: TargetHandle,
    instance: DaemonInstance,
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
        self.instance == other.instance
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
            instance: self.instance.clone(),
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
            instance: DaemonInstance::new(daemon_id, daemon_instance_id),
        }
    }

    pub fn name(&self) -> &str {
        &self.name
    }

    pub(super) fn instance(&self) -> &DaemonInstance {
        &self.instance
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

    pub(super) fn instance_connection(&self) -> InstanceConnection {
        self.handle.instance_connection(&self.instance)
    }

    pub(super) fn validate_link(
        &self,
        link: &crate::daemon_link::DaemonLink,
    ) -> anyhow::Result<()> {
        let info = link.cached_info();
        if self.instance.matches(&info) {
            return Ok(());
        }
        Err(remote_exec_proto::error::Error::new(
            remote_exec_proto::rpc::RpcErrorCode::ForwardUnavailable,
            "forward link does not belong to its original daemon instance",
        )
        .with_target(&self.name)
        .with_instance_id(&self.instance.instance_id)
        .into())
    }

    pub(super) fn daemon_link(&self) -> Option<Arc<crate::daemon_link::DaemonLink>> {
        self.handle.daemon_link()
    }
}
