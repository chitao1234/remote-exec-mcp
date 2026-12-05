use std::collections::BTreeMap;
use std::sync::Arc;
use std::time::Duration;

use tokio::time::Instant;

use super::{TargetHandle, VerifiedTarget};
use crate::daemon_client::{DaemonIdentityDirectory, DaemonInstance, TargetIdentityBinding};
use crate::daemon_link::DaemonLink;

#[derive(Clone, Default)]
pub(crate) struct TargetRoutes {
    pub(crate) targets: BTreeMap<String, TargetHandle>,
    pub(crate) identities: DaemonIdentityDirectory,
    pub(crate) _local_binding: Option<TargetIdentityBinding>,
}

pub(crate) enum DaemonEndpoint<'a> {
    Bound {
        name: Arc<str>,
        target: &'a TargetHandle,
    },
    AwaitingIdentity(Duration),
    Removed,
}

pub(crate) enum InstanceConnection {
    Connected(Arc<DaemonLink>, Duration),
    Restarted,
    Rebound,
    Unavailable,
}

impl TargetRoutes {
    pub(crate) fn bound(&self, daemon_id: &str) -> Option<(Arc<str>, &TargetHandle)> {
        let name = self.identities.target_for(daemon_id)?;
        let target = self.targets.get(name.as_ref())?;
        Some((name, target))
    }

    pub(crate) fn instance_connection(&self, instance: &DaemonInstance) -> InstanceConnection {
        let Some((_, target)) = self.bound(&instance.daemon_id) else {
            return InstanceConnection::Unavailable;
        };
        match target.instance_connection(instance) {
            InstanceConnection::Rebound => InstanceConnection::Unavailable,
            connection => connection,
        }
    }

    pub(crate) fn classify(&self, daemon_id: &str) -> DaemonEndpoint<'_> {
        if let Some((name, target)) = self.bound(daemon_id) {
            return DaemonEndpoint::Bound { name, target };
        }
        let wait = self
            .targets
            .values()
            .filter_map(|target| {
                if target.cached_daemon_info().is_none() && target.could_resolve_daemon(daemon_id) {
                    Some(target.admission_budget())
                } else {
                    None
                }
            })
            .max();
        // A first activation may have completed while examining a target.
        if let Some((name, target)) = self.bound(daemon_id) {
            return DaemonEndpoint::Bound { name, target };
        }
        match wait {
            Some(wait) => DaemonEndpoint::AwaitingIdentity(wait),
            None => DaemonEndpoint::Removed,
        }
    }

    pub(crate) async fn resolve(
        &self,
        daemon_id: &str,
    ) -> anyhow::Result<Option<(Arc<str>, VerifiedTarget<'_>)>> {
        let mut changes = self.identities.subscribe();
        let mut deadline = None;
        loop {
            changes.borrow_and_update();
            match self.classify(daemon_id) {
                DaemonEndpoint::Bound { name, target } => {
                    let deadline = *deadline.get_or_insert_with(|| target.request_deadline());
                    tokio::select! {
                        biased;
                        result = target.resolve_until(deadline) => {
                            let verified = result?;
                            if verified.info().daemon_id == daemon_id {
                                return Ok(Some((name, verified)));
                            }
                        }
                        changed = changes.changed() => { changed?; }
                    }
                    anyhow::ensure!(
                        Instant::now() < deadline,
                        "daemon binding changed while connecting"
                    );
                }
                DaemonEndpoint::AwaitingIdentity(wait) => {
                    let deadline = *deadline.get_or_insert_with(|| Instant::now() + wait);
                    tokio::time::timeout_at(deadline, changes.changed())
                        .await
                        .map_err(|_| anyhow::anyhow!("saved daemon identity is not verified yet; recovery remains pending"))??;
                }
                DaemonEndpoint::Removed => return Ok(None),
            }
        }
    }
}
