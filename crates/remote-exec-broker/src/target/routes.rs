use std::collections::{BTreeMap, BTreeSet, HashSet};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use anyhow::Context as _;
use tokio::time::Instant;

use super::{TargetHandle, VerifiedTarget};
use crate::config::ReverseTransport;
use crate::daemon_client::{DaemonIdentityDirectory, DaemonInstance, TargetIdentityBinding};
use crate::daemon_link::DaemonLink;

#[derive(Default)]
pub(crate) struct TargetRoutes {
    table: Mutex<RouteTable>,
    pub(crate) identities: DaemonIdentityDirectory,
    _local_binding: Option<TargetIdentityBinding>,
    dynamic_reverse: BTreeMap<ReverseTransport, Duration>,
}

#[derive(Default)]
struct RouteTable {
    targets: BTreeMap<String, TargetHandle>,
    pending_reverse: BTreeSet<String>,
}

pub(crate) struct DynamicRegistration<'a> {
    routes: &'a TargetRoutes,
    name: &'a str,
    pub(crate) existing: Option<TargetHandle>,
}

impl DynamicRegistration<'_> {
    pub(crate) fn publish(&self, handle: TargetHandle) {
        self.routes
            .table
            .lock()
            .unwrap()
            .targets
            .insert(self.name.into(), handle);
    }
}

impl Drop for DynamicRegistration<'_> {
    fn drop(&mut self) {
        self.routes
            .table
            .lock()
            .unwrap()
            .pending_reverse
            .remove(self.name);
    }
}

pub(crate) enum DaemonEndpoint {
    Bound {
        name: Arc<str>,
        target: TargetHandle,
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
    pub(crate) fn new(
        targets: BTreeMap<String, TargetHandle>,
        identities: DaemonIdentityDirectory,
        local_binding: Option<TargetIdentityBinding>,
        dynamic_reverse: BTreeMap<ReverseTransport, Duration>,
    ) -> Self {
        Self {
            table: Mutex::new(RouteTable {
                targets,
                pending_reverse: BTreeSet::new(),
            }),
            identities,
            _local_binding: local_binding,
            dynamic_reverse,
        }
    }

    pub(crate) fn len(&self) -> usize {
        self.table.lock().unwrap().targets.len()
    }

    pub(crate) fn get(&self, name: &str) -> Option<TargetHandle> {
        self.table.lock().unwrap().targets.get(name).cloned()
    }

    pub(crate) fn evict_dynamic(&self, name: &str) -> anyhow::Result<()> {
        let mut table = self.table.lock().unwrap();
        anyhow::ensure!(
            !table.pending_reverse.contains(name),
            "dynamic target `{name}` has a registration in progress"
        );
        let target = table
            .targets
            .get(name)
            .cloned()
            .with_context(|| format!("unknown target `{name}`"))?;
        anyhow::ensure!(
            target.dynamic_reverse().is_some(),
            "target `{name}` is statically configured and cannot be evicted"
        );
        let backend = target.backend();
        let client = backend
            .remote_client()
            .context("dynamic target `{name}` has no remote client")?;
        anyhow::ensure!(
            client.connection_snapshot().link.is_none(),
            "dynamic target `{name}` is still connected"
        );
        table.targets.remove(name);
        Ok(())
    }

    pub(crate) fn snapshot(&self) -> BTreeMap<String, TargetHandle> {
        self.table.lock().unwrap().targets.clone()
    }

    #[cfg(test)]
    pub(crate) fn insert_for_test(&self, name: String, handle: TargetHandle) {
        self.table.lock().unwrap().targets.insert(name, handle);
    }

    pub(crate) fn reserve_dynamic<'a>(
        &'a self,
        name: &'a str,
        transport: ReverseTransport,
    ) -> anyhow::Result<DynamicRegistration<'a>> {
        let mut table = self.table.lock().unwrap();
        let existing = table.targets.get(name).cloned();
        if let Some(target) = &existing {
            anyhow::ensure!(
                target.dynamic_reverse() == Some(transport),
                "reverse target `{name}` belongs to another transport or is statically configured"
            );
        }
        anyhow::ensure!(
            table.pending_reverse.insert(name.into()),
            "reverse target `{name}` already has a registration in progress"
        );
        Ok(DynamicRegistration {
            routes: self,
            name,
            existing,
        })
    }

    pub(crate) fn has_dynamic_reverse(&self) -> bool {
        !self.dynamic_reverse.is_empty()
    }

    pub(crate) fn expire_dynamic(
        &self,
        protected: &HashSet<(ReverseTransport, String)>,
        cutoff: Instant,
    ) {
        let removed = {
            let mut table = self.table.lock().unwrap();
            let RouteTable {
                targets,
                pending_reverse,
            } = &mut *table;
            let expired: Vec<_> = targets
                .iter()
                .filter_map(|(name, target)| {
                    let transport = target.dynamic_reverse()?;
                    if pending_reverse.contains(name) {
                        return None;
                    }
                    let client = target.backend.remote_client()?;
                    let snapshot = client.connection_snapshot();
                    (snapshot
                        .disconnected_at
                        .is_some_and(|since| since <= cutoff)
                        && snapshot.last_info.is_some_and(|info| {
                            !protected.contains(&(transport, info.daemon_id.clone()))
                        }))
                    .then(|| name.clone())
                })
                .collect();
            expired
                .iter()
                .filter_map(|name| targets.remove(name))
                .collect::<Vec<_>>()
        };
        drop(removed);
    }

    fn bound(
        &self,
        daemon_id: &str,
        dynamic_reverse: Option<ReverseTransport>,
    ) -> Option<(Arc<str>, TargetHandle)> {
        let name = self.identities.target_for(daemon_id, dynamic_reverse)?;
        let target = self.get(name.as_ref())?;
        if target.dynamic_reverse() != dynamic_reverse {
            return None;
        }
        Some((name, target))
    }

    pub(crate) fn instance_connection(&self, instance: &DaemonInstance) -> InstanceConnection {
        let Some((_, target)) = self.bound(&instance.daemon_id, instance.dynamic_reverse) else {
            return InstanceConnection::Unavailable;
        };
        match target.instance_connection(instance) {
            InstanceConnection::Rebound => InstanceConnection::Unavailable,
            connection => connection,
        }
    }

    pub(crate) fn classify(
        &self,
        daemon_id: &str,
        dynamic_reverse: Option<ReverseTransport>,
    ) -> DaemonEndpoint {
        if let Some((name, target)) = self.bound(daemon_id, dynamic_reverse) {
            return DaemonEndpoint::Bound { name, target };
        }
        let wait = match dynamic_reverse {
            Some(transport) => self.dynamic_reverse.get(&transport).copied(),
            None => self
                .table
                .lock()
                .unwrap()
                .targets
                .values()
                .filter(|target| {
                    target.dynamic_reverse().is_none()
                        && target.cached_daemon_info().is_none()
                        && target.could_resolve_daemon(daemon_id)
                })
                .map(TargetHandle::admission_budget)
                .max(),
        };
        // A first activation may have completed while examining a target.
        if let Some((name, target)) = self.bound(daemon_id, dynamic_reverse) {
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
        dynamic_reverse: Option<ReverseTransport>,
    ) -> anyhow::Result<Option<(Arc<str>, VerifiedTarget)>> {
        let mut changes = self.identities.subscribe();
        let mut deadline = None;
        loop {
            changes.borrow_and_update();
            match self.classify(daemon_id, dynamic_reverse) {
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
                        .map_err(|_| remote_exec_proto::error::Error::new(
                            remote_exec_proto::rpc::RpcErrorCode::DaemonUnavailable,
                            "saved daemon identity is not verified yet; recovery remains pending",
                        ))??;
                }
                DaemonEndpoint::Removed => return Ok(None),
            }
        }
    }
}
